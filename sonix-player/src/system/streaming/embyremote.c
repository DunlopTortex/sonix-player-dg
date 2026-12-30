#include "embyremote.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#include "src/system/core/json.h"
#include "src/system/core/utils.h"
#include "src/system/net/wifi.h"
#include "src/system/streaming/embyws.h"

#define TICKS_PER_MS 10000LL
#define PROGRESS_INTERVAL_MS 5000ULL
#define DEFAULT_KEEPALIVE_MS 30000ULL
#define CMD_QUEUE_MAX 16
#define REPORT_QUEUE_MAX 16
#define MAX_REMOTE_TRACKS 200

// ---------------------------------------------------------------------------
// Pure protocol builders & parsers
// ---------------------------------------------------------------------------

const char *embyremote_to_repeat_mode(playback_mode_t mode) {
	if (mode == PLAYBACK_MODE_REPEAT_ALL || mode == PLAYBACK_MODE_SHUFFLE_REPEAT) {
		return "RepeatAll";
	}
	if (mode == PLAYBACK_MODE_REPEAT_ONE) {
		return "RepeatOne";
	}
	return "RepeatNone";
}

playback_mode_t embyremote_from_repeat_mode(const char *mode_str) {
	if (!mode_str) {
		return PLAYBACK_MODE_NORMAL;
	}
	if (strcasecmp(mode_str, "RepeatAll") == 0) {
		return PLAYBACK_MODE_REPEAT_ALL;
	}
	if (strcasecmp(mode_str, "RepeatOne") == 0) {
		return PLAYBACK_MODE_REPEAT_ONE;
	}
	return PLAYBACK_MODE_NORMAL;
}

double embyremote_ticks_to_secs(long long ticks) {
	if (ticks <= 0) {
		return 0.0;
	}
	return (double)ticks / 10000000.0;
}

bool embyremote_build_capabilities_json(const char *device_id, char *out, size_t out_size) {
	if (!out || out_size == 0) {
		return false;
	}
	char esc_id[128];
	emby_json_escape(device_id ? device_id : "", esc_id, sizeof(esc_id));
	int n = snprintf(out, out_size,
					 "{\"Id\":\"%s\","
					 "\"PlayableMediaTypes\":[\"Audio\"],"
					 "\"SupportedCommands\":["
					 "\"VolumeUp\",\"VolumeDown\",\"Mute\",\"Unmute\",\"ToggleMute\","
					 "\"SetVolume\",\"SetRepeatMode\",\"SetShuffleQueue\","
					 "\"Play\",\"PlayNext\",\"PlayState\",\"PlayMediaSource\"],"
					 "\"SupportsMediaControl\":true,"
					 "\"SupportsPersistentIdentifier\":true,"
					 "\"SupportsSync\":false}",
					 esc_id);
	return n > 0 && (size_t)n < out_size;
}

void embyremote_build_keepalive_json(char *out, size_t out_size) {
	snprintf(out, out_size, "{\"MessageType\":\"KeepAlive\",\"Data\":\"\"}");
}

bool embyremote_build_playback_info_json(const char *item_id, const char *play_session_id, long long position_ms,
										 long long duration_ms, bool paused, bool muted, int volume_level,
										 playback_mode_t mode, const char *event_name, char *out, size_t out_size) {
	if (!out || out_size == 0 || !item_id || !item_id[0]) {
		return false;
	}
	if (position_ms < 0) {
		position_ms = 0;
	}
	if (volume_level < 0) {
		volume_level = 0;
	} else if (volume_level > 100) {
		volume_level = 100;
	}
	bool shuffle = (mode == PLAYBACK_MODE_SHUFFLE || mode == PLAYBACK_MODE_SHUFFLE_REPEAT);

	char esc_item[160];
	char esc_sess[160];
	char esc_evt[64];
	emby_json_escape(item_id, esc_item, sizeof(esc_item));
	emby_json_escape(play_session_id ? play_session_id : "", esc_sess, sizeof(esc_sess));
	emby_json_escape(event_name ? event_name : "", esc_evt, sizeof(esc_evt));

	int n = snprintf(out, out_size,
					 "{\"ItemId\":\"%s\",\"MediaSourceId\":\"%s\",\"PlaySessionId\":\"%s\","
					 "\"CanSeek\":true,\"IsPaused\":%s,\"IsMuted\":%s,\"VolumeLevel\":%d,"
					 "\"PositionTicks\":%lld,\"PlayMethod\":\"DirectStream\","
					 "\"RepeatMode\":\"%s\",\"Shuffle\":%s",
					 esc_item, esc_item, esc_sess, paused ? "true" : "false", muted ? "true" : "false", volume_level,
					 position_ms * TICKS_PER_MS, embyremote_to_repeat_mode(mode), shuffle ? "true" : "false");
	if (n <= 0 || (size_t)n >= out_size) {
		return false;
	}
	if (duration_ms > 0) {
		int w = snprintf(out + n, out_size - (size_t)n, ",\"RunTimeTicks\":%lld", duration_ms * TICKS_PER_MS);
		if (w <= 0 || (size_t)(n + w) >= out_size) {
			return false;
		}
		n += w;
	}
	if (esc_evt[0]) {
		int w = snprintf(out + n, out_size - (size_t)n, ",\"EventName\":\"%s\"", esc_evt);
		if (w <= 0 || (size_t)(n + w) >= out_size) {
			return false;
		}
		n += w;
	}
	int w = snprintf(out + n, out_size - (size_t)n, "}");
	return w > 0 && (size_t)(n + w) < out_size;
}

void embyremote_free_message(embyremote_msg_t *msg) {
	if (!msg) {
		return;
	}
	if (msg->item_ids) {
		for (int i = 0; i < msg->item_id_count; i++) {
			free(msg->item_ids[i]);
		}
		free(msg->item_ids);
		msg->item_ids = NULL;
	}
	msg->item_id_count = 0;
}

bool embyremote_parse_message(const char *json, embyremote_msg_t *out) {
	if (!json || !json[0] || !out) {
		return false;
	}
	memset(out, 0, sizeof(*out));

	json_doc_t doc;
	if (!json_parse(json, &doc)) {
		return false;
	}
	int root = json_root(&doc);
	char type[48] = "";
	if (!json_obj_str(&doc, root, "MessageType", type, sizeof(type)) || !type[0]) {
		json_free(&doc);
		return false;
	}

	if (strcmp(type, "ForceKeepAlive") == 0) {
		out->type = EMBY_MSG_FORCE_KEEPALIVE;
		out->keepalive_secs = (int)json_obj_long(&doc, root, "Data", 60);
		if (out->keepalive_secs <= 0) {
			out->keepalive_secs = 60;
		}
		json_free(&doc);
		return true;
	}

	if (strcmp(type, "Play") == 0) {
		int data = json_get(&doc, root, "Data");
		if (data < 0) {
			json_free(&doc);
			return false;
		}
		out->type = EMBY_MSG_PLAY;
		if (!json_obj_str(&doc, data, "PlayCommand", out->play_command, sizeof(out->play_command)) ||
			!out->play_command[0]) {
			snprintf(out->play_command, sizeof(out->play_command), "PlayNow");
		}
		out->start_index = (int)json_obj_long(&doc, data, "StartIndex", 0);
		if (out->start_index < 0) {
			out->start_index = 0;
		}
		out->start_position_ticks = json_obj_llong(&doc, data, "StartPositionTicks", 0);
		if (out->start_position_ticks < 0) {
			out->start_position_ticks = 0;
		}
		int ids = json_get(&doc, data, "ItemIds");
		if (ids >= 0 && doc.toks[ids].type == JSON_ARRAY) {
			int len = json_len(&doc, ids);
			if (len > 0) {
				out->item_ids = calloc((size_t)len, sizeof(char *));
				if (out->item_ids) {
					for (int i = 0; i < len; i++) {
						int elem = json_at(&doc, ids, i);
						char id[EMBY_ID_MAX] = "";
						if (elem >= 0 && doc.toks[elem].type == JSON_NUMBER) {
							long long num = json_llong(&doc, elem, -1);
							if (num >= 0) {
								snprintf(id, sizeof(id), "%lld", num);
							}
						} else {
							json_str(&doc, elem, id, sizeof(id));
						}
						if (id[0]) {
							out->item_ids[out->item_id_count] = strdup(id);
							if (out->item_ids[out->item_id_count]) {
								out->item_id_count++;
							}
						}
					}
				}
			}
		}
		json_free(&doc);
		return true;
	}

	if (strcmp(type, "Playstate") == 0) {
		int data = json_get(&doc, root, "Data");
		if (data < 0) {
			json_free(&doc);
			return false;
		}
		out->type = EMBY_MSG_PLAYSTATE;
		json_obj_str(&doc, data, "Command", out->playstate_command, sizeof(out->playstate_command));
		out->seek_position_ticks = json_obj_llong(&doc, data, "SeekPositionTicks", 0);
		if (out->seek_position_ticks < 0) {
			out->seek_position_ticks = 0;
		}
		json_free(&doc);
		return true;
	}

	if (strcmp(type, "GeneralCommand") == 0) {
		int data = json_get(&doc, root, "Data");
		if (data < 0) {
			json_free(&doc);
			return false;
		}
		out->type = EMBY_MSG_GENERAL_COMMAND;
		json_obj_str(&doc, data, "Name", out->general_name, sizeof(out->general_name));
		int args = json_get(&doc, data, "Arguments");
		if (args >= 0) {
			int vol_tok = json_get(&doc, args, "Volume");
			if (vol_tok >= 0) {
				char vbuf[32] = "";
				if (json_str(&doc, vol_tok, vbuf, sizeof(vbuf)) && vbuf[0]) {
					char *end = NULL;
					long v = strtol(vbuf, &end, 10);
					if (end && end != vbuf) {
						out->volume_arg = (int)v;
						out->has_volume_arg = true;
					}
				} else if (doc.toks[vol_tok].type == JSON_NUMBER) {
					out->volume_arg = (int)json_long(&doc, vol_tok, -1);
					out->has_volume_arg = out->volume_arg >= 0;
				}
			}
			json_obj_str(&doc, args, "RepeatMode", out->repeat_mode_arg, sizeof(out->repeat_mode_arg));

			char shuf_mode[32] = "";
			if (json_obj_str(&doc, args, "ShuffleMode", shuf_mode, sizeof(shuf_mode)) && shuf_mode[0]) {
				out->shuffle_arg = strcasecmp(shuf_mode, "Shuffle") == 0;
			} else {
				int st = json_get(&doc, args, "Shuffle");
				if (st >= 0) {
					char sb[16] = "";
					if (json_str(&doc, st, sb, sizeof(sb))) {
						out->shuffle_arg = strcasecmp(sb, "true") == 0;
					} else {
						out->shuffle_arg = json_bool(&doc, st, false);
					}
				}
			}
		}
		json_free(&doc);
		return true;
	}

	out->type = EMBY_MSG_UNKNOWN;
	json_free(&doc);
	return true;
}

// ---------------------------------------------------------------------------
// Service state, queues, and background threads
// ---------------------------------------------------------------------------

static uint64_t mono_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static void generate_session_id(char *out, size_t size) {
	unsigned char rnd[16];
	FILE *f = fopen("/dev/urandom", "rb");
	bool ok = f && fread(rnd, 1, sizeof(rnd), f) == sizeof(rnd);
	if (f) {
		fclose(f);
	}
	if (!ok) {
		unsigned int s = (unsigned int)time(NULL) ^ (unsigned int)getpid();
		for (size_t i = 0; i < sizeof(rnd); i++) {
			s = s * 1103515245u + 12345u;
			rnd[i] = (unsigned char)((s >> 16) & 0xff);
		}
	}
	snprintf(out, size, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", rnd[0], rnd[1], rnd[2],
			 rnd[3], rnd[4], rnd[5], rnd[6], rnd[7], rnd[8], rnd[9], rnd[10], rnd[11], rnd[12], rnd[13], rnd[14],
			 rnd[15]);
}

static pthread_mutex_t svc_lock = PTHREAD_MUTEX_INITIALIZER;
static embyremote_state_t svc_state = EMBY_REMOTE_OFF;
static unsigned svc_serial = 1;
static unsigned svc_gen = 1;
static bool svc_running;
static embyws_t *active_ws;

// Command queue (network/resolver -> GUI thread)
static pthread_mutex_t cmd_lock = PTHREAD_MUTEX_INITIALIZER;
static embyremote_cmd_t cmd_ring[CMD_QUEUE_MAX];
static int cmd_head;
static int cmd_tail;

// Report queue (GUI thread -> background HTTP reporter)
typedef enum {
	REPORT_PLAYING = 0,
	REPORT_PROGRESS,
	REPORT_STOPPED,
} report_kind_t;

typedef struct {
	report_kind_t kind;
	char payload[768];
} report_item_t;

static pthread_mutex_t rep_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t rep_ready = PTHREAD_COND_INITIALIZER;
static report_item_t rep_ring[REPORT_QUEUE_MAX];
static int rep_head;
static int rep_tail;
static bool rep_started;
static volatile bool rep_stop;

// Playback state tracking (accessed from GUI thread + shutdown)
static pthread_mutex_t pb_lock = PTHREAD_MUTEX_INITIALIZER;
static char pb_item_id[EMBY_ID_MAX];
static char pb_session_id[64];
static long long pb_last_pos_ms;
static long long pb_last_dur_ms;
static bool pb_last_paused;
static bool pb_last_muted;
static int pb_last_volume = -1;
static playback_mode_t pb_last_mode = PLAYBACK_MODE_NORMAL;
static uint64_t pb_last_report_ms;

static void set_state(embyremote_state_t st) {
	pthread_mutex_lock(&svc_lock);
	if (svc_state != st) {
		svc_state = st;
		svc_serial++;
	}
	pthread_mutex_unlock(&svc_lock);
}

embyremote_state_t embyremote_state(void) {
	pthread_mutex_lock(&svc_lock);
	embyremote_state_t st = svc_state;
	pthread_mutex_unlock(&svc_lock);
	return st;
}

bool embyremote_active(void) {
	embyremote_state_t st = embyremote_state();
	return st == EMBY_REMOTE_CONNECTING || st == EMBY_REMOTE_READY;
}

unsigned embyremote_serial(void) {
	pthread_mutex_lock(&svc_lock);
	unsigned s = svc_serial;
	pthread_mutex_unlock(&svc_lock);
	return s;
}

void embyremote_cmd_free(embyremote_cmd_t *cmd) {
	if (!cmd) {
		return;
	}
	free(cmd->tracks);
	cmd->tracks = NULL;
	cmd->track_count = 0;
}

static void push_cmd(const embyremote_cmd_t *cmd) {
	pthread_mutex_lock(&cmd_lock);
	int next = (cmd_tail + 1) % CMD_QUEUE_MAX;
	if (next == cmd_head) {
		// Queue full: drop oldest cleanly.
		embyremote_cmd_free(&cmd_ring[cmd_head]);
		cmd_head = (cmd_head + 1) % CMD_QUEUE_MAX;
	}
	cmd_ring[cmd_tail] = *cmd;
	cmd_tail = next;
	pthread_mutex_unlock(&cmd_lock);
}

bool embyremote_take_command(embyremote_cmd_t *out) {
	if (!out) {
		return false;
	}
	pthread_mutex_lock(&cmd_lock);
	if (cmd_head == cmd_tail) {
		pthread_mutex_unlock(&cmd_lock);
		return false;
	}
	*out = cmd_ring[cmd_head];
	memset(&cmd_ring[cmd_head], 0, sizeof(cmd_ring[cmd_head]));
	cmd_head = (cmd_head + 1) % CMD_QUEUE_MAX;
	pthread_mutex_unlock(&cmd_lock);
	return true;
}

static void *reporter_main(void *arg) {
	(void)arg;
	thread_be_background("emby report");
	for (;;) {
		pthread_mutex_lock(&rep_lock);
		while (rep_head == rep_tail && !rep_stop) {
			pthread_cond_wait(&rep_ready, &rep_lock);
		}
		if (rep_head == rep_tail && rep_stop) {
			pthread_mutex_unlock(&rep_lock);
			break;
		}
		report_item_t item = rep_ring[rep_head];
		rep_head = (rep_head + 1) % REPORT_QUEUE_MAX;
		pthread_mutex_unlock(&rep_lock);

		if (!emby_logged_in()) {
			continue;
		}
		switch (item.kind) {
		case REPORT_PLAYING:
			emby_report_playing(item.payload);
			break;
		case REPORT_PROGRESS:
			emby_report_progress(item.payload);
			break;
		case REPORT_STOPPED:
			emby_report_stopped(item.payload);
			break;
		}
	}
	return NULL;
}

static void ensure_reporter_started(void) {
	pthread_mutex_lock(&rep_lock);
	if (!rep_started) {
		rep_stop = false;
		pthread_t t;
		if (pthread_create(&t, NULL, reporter_main, NULL) == 0) {
			pthread_detach(t);
			rep_started = true;
		}
	}
	pthread_mutex_unlock(&rep_lock);
}

static void queue_report(report_kind_t kind, const char *payload) {
	if (!payload || !payload[0]) {
		return;
	}
	ensure_reporter_started();
	pthread_mutex_lock(&rep_lock);
	int next = (rep_tail + 1) % REPORT_QUEUE_MAX;
	if (next == rep_head) {
		rep_head = (rep_head + 1) % REPORT_QUEUE_MAX;
	}
	rep_ring[rep_tail].kind = kind;
	snprintf(rep_ring[rep_tail].payload, sizeof(rep_ring[rep_tail].payload), "%s", payload);
	rep_tail = next;
	pthread_cond_signal(&rep_ready);
	pthread_mutex_unlock(&rep_lock);
}

void embyremote_set_play_session(const char *session_id) {
	pthread_mutex_lock(&pb_lock);
	snprintf(pb_session_id, sizeof(pb_session_id), "%s", session_id ? session_id : "");
	pthread_mutex_unlock(&pb_lock);
}

void embyremote_publish_playback(const embyremote_playback_t *pb) {
	if (!pb || !emby_logged_in()) {
		return;
	}

	char payload[768];
	uint64_t now = mono_ms();
	long long pos_ms = pb->position_secs > 0 ? (long long)(pb->position_secs * 1000.0) : 0;
	long long dur_ms = pb->duration_secs > 0 ? (long long)(pb->duration_secs * 1000.0) : 0;
	bool paused = !pb->playing;

	pthread_mutex_lock(&pb_lock);

	if (!pb->item_id[0]) {
		if (pb_item_id[0]) {
			if (embyremote_build_playback_info_json(pb_item_id, pb_session_id, pb_last_pos_ms, pb_last_dur_ms, true,
													pb->muted, pb->volume, PLAYBACK_MODE_NORMAL, NULL, payload,
													sizeof(payload))) {
				queue_report(REPORT_STOPPED, payload);
			}
			pb_item_id[0] = '\0';
		}
		pthread_mutex_unlock(&pb_lock);
		return;
	}

	if (strcmp(pb->item_id, pb_item_id) != 0) {
		if (pb_item_id[0]) {
			if (embyremote_build_playback_info_json(pb_item_id, pb_session_id, pb_last_pos_ms, pb_last_dur_ms, true,
													pb_last_muted, pb_last_volume >= 0 ? pb_last_volume : pb->volume,
													PLAYBACK_MODE_NORMAL, NULL, payload, sizeof(payload))) {
				queue_report(REPORT_STOPPED, payload);
			}
		}
		if (!pb_session_id[0]) {
			generate_session_id(pb_session_id, sizeof(pb_session_id));
		}
		snprintf(pb_item_id, sizeof(pb_item_id), "%s", pb->item_id);
		pb_last_pos_ms = pos_ms;
		pb_last_dur_ms = dur_ms;
		pb_last_paused = paused;
		pb_last_muted = pb->muted;
		pb_last_volume = pb->volume;
		pb_last_mode = pb->mode;
		pb_last_report_ms = now;
		if (embyremote_build_playback_info_json(pb_item_id, pb_session_id, pos_ms, dur_ms, paused, pb->muted,
												pb->volume, pb->mode, NULL, payload, sizeof(payload))) {
			queue_report(REPORT_PLAYING, payload);
		}
		pthread_mutex_unlock(&pb_lock);
		return;
	}

	const char *event = NULL;
	if (paused != pb_last_paused) {
		event = paused ? "Pause" : "Unpause";
	} else if (pb->volume != pb_last_volume || pb->muted != pb_last_muted) {
		event = "VolumeChange";
	} else if (pb->mode != pb_last_mode) {
		event = "RepeatModeChange";
	} else if (!paused && (now - pb_last_report_ms >= PROGRESS_INTERVAL_MS ||
						   llabs(pos_ms - pb_last_pos_ms) >= 3500)) {
		event = "TimeUpdate";
	}

	pb_last_pos_ms = pos_ms;
	pb_last_dur_ms = dur_ms;
	pb_last_paused = paused;
	pb_last_muted = pb->muted;
	pb_last_volume = pb->volume;
	pb_last_mode = pb->mode;

	if (event) {
		pb_last_report_ms = now;
		if (embyremote_build_playback_info_json(pb_item_id, pb_session_id, pos_ms, dur_ms, paused, pb->muted,
												pb->volume, pb->mode, event, payload, sizeof(payload))) {
			queue_report(REPORT_PROGRESS, payload);
		}
	}
	pthread_mutex_unlock(&pb_lock);
}

// ---------------------------------------------------------------------------
// Async Play item resolver (runs off the WebSocket read thread)
// ---------------------------------------------------------------------------

typedef struct {
	char **item_ids;
	int count;
	char play_command[32];
	int start_index;
	long long start_ticks;
} resolve_job_t;

static void *resolve_play_thread(void *arg) {
	thread_be_background("emby resolve");
	resolve_job_t *job = arg;

	emby_track_t *tracks = calloc(MAX_REMOTE_TRACKS, sizeof(*tracks));
	if (tracks) {
		int n = emby_resolve_play_items((const char *const *)job->item_ids, job->count, tracks, MAX_REMOTE_TRACKS);
		if (n > 0) {
			printf("embyremote: resolved %d track(s) for %s (start=%d)\n", n, job->play_command, job->start_index);
			embyremote_cmd_t cmd;
			memset(&cmd, 0, sizeof(cmd));
			cmd.kind = EMBY_CMD_PLAY_TRACKS;
			cmd.tracks = tracks;
			cmd.track_count = n;
			snprintf(cmd.play_command, sizeof(cmd.play_command), "%s", job->play_command);
			cmd.start_index = job->start_index;
			cmd.start_pos_secs = embyremote_ticks_to_secs(job->start_ticks);
			generate_session_id(cmd.play_session_id, sizeof(cmd.play_session_id));
			push_cmd(&cmd);
			tracks = NULL;
		} else {
			fprintf(stderr, "embyremote: Play resolved no tracks (rc=%d, err=%s)\n", n, emby_last_error());
			free(tracks);
		}
	}

	for (int i = 0; i < job->count; i++) {
		free(job->item_ids[i]);
	}
	free(job->item_ids);
	free(job);
	return NULL;
}

// ---------------------------------------------------------------------------
// WebSocket callbacks & connection loop
// ---------------------------------------------------------------------------

typedef struct {
	unsigned gen;
	bool opened;
	uint64_t keepalive_ms;
	uint64_t last_keepalive_ms;
} ws_ctx_t;

static bool gen_is_current(unsigned gen) {
	pthread_mutex_lock(&svc_lock);
	bool cur = (svc_gen == gen);
	pthread_mutex_unlock(&svc_lock);
	return cur;
}

static void ws_on_open(embyws_t *ws, void *user) {
	(void)ws;
	ws_ctx_t *ctx = user;
	ctx->opened = true;
	ctx->keepalive_ms = DEFAULT_KEEPALIVE_MS;
	ctx->last_keepalive_ms = mono_ms();
	printf("embyremote: WebSocket connected\n");

	char caps[512];
	if (embyremote_build_capabilities_json(emby_device_id(), caps, sizeof(caps))) {
		if (emby_report_capabilities(caps)) {
			printf("embyremote: capabilities registered\n");
		} else {
			fprintf(stderr, "embyremote: capability registration failed: %s\n", emby_last_error());
		}
	}
	if (gen_is_current(ctx->gen)) {
		set_state(EMBY_REMOTE_READY);
	}
}

static void ws_on_tick(embyws_t *ws, void *user) {
	ws_ctx_t *ctx = user;
	if (!gen_is_current(ctx->gen)) {
		embyws_close(ws);
		return;
	}
	uint64_t now = mono_ms();
	if (now - ctx->last_keepalive_ms >= ctx->keepalive_ms) {
		char ka[64];
		embyremote_build_keepalive_json(ka, sizeof(ka));
		// Send both Emby's JSON KeepAlive and an RFC 6455 Ping so Emby replies
		// with a Pong frame, refreshing the socket's receive timestamp and
		// keeping the connection alive indefinitely while idle.
		if (embyws_send_text(ws, ka, strlen(ka)) && embyws_send_ping(ws)) {
			ctx->last_keepalive_ms = now;
		}
	}
}

static void ws_on_message(embyws_t *ws, const char *text, size_t len, void *user) {
	(void)ws;
	(void)len;
	ws_ctx_t *ctx = user;

	embyremote_msg_t msg;
	if (!embyremote_parse_message(text, &msg)) {
		return;
	}

	switch (msg.type) {
	case EMBY_MSG_FORCE_KEEPALIVE: {
		uint64_t interval = (uint64_t)msg.keepalive_secs * 500ULL;
		if (interval < 15000ULL) {
			interval = 15000ULL;
		}
		ctx->keepalive_ms = interval;
		break;
	}

	case EMBY_MSG_PLAY:
		printf("embyremote: received Play (%s, %d item id(s), start=%d)\n", msg.play_command, msg.item_id_count,
			   msg.start_index);
		if (msg.item_id_count > 0) {
			resolve_job_t *job = calloc(1, sizeof(*job));
			if (job) {
				job->item_ids = msg.item_ids;
				job->count = msg.item_id_count;
				msg.item_ids = NULL;
				msg.item_id_count = 0;
				snprintf(job->play_command, sizeof(job->play_command), "%s", msg.play_command);
				job->start_index = msg.start_index;
				job->start_ticks = msg.start_position_ticks;

				pthread_t t;
				if (pthread_create(&t, NULL, resolve_play_thread, job) == 0) {
					pthread_detach(t);
				} else {
					for (int i = 0; i < job->count; i++) {
						free(job->item_ids[i]);
					}
					free(job->item_ids);
					free(job);
				}
			}
		}
		break;

	case EMBY_MSG_PLAYSTATE: {
		embyremote_cmd_t cmd;
		memset(&cmd, 0, sizeof(cmd));
		if (strcmp(msg.playstate_command, "Pause") == 0) {
			cmd.kind = EMBY_CMD_PAUSE;
		} else if (strcmp(msg.playstate_command, "Unpause") == 0) {
			cmd.kind = EMBY_CMD_UNPAUSE;
		} else if (strcmp(msg.playstate_command, "PlayPause") == 0) {
			cmd.kind = EMBY_CMD_PLAY_PAUSE;
		} else if (strcmp(msg.playstate_command, "Stop") == 0) {
			cmd.kind = EMBY_CMD_STOP;
		} else if (strcmp(msg.playstate_command, "NextTrack") == 0) {
			cmd.kind = EMBY_CMD_NEXT;
		} else if (strcmp(msg.playstate_command, "PreviousTrack") == 0) {
			cmd.kind = EMBY_CMD_PREV;
		} else if (strcmp(msg.playstate_command, "Seek") == 0) {
			cmd.kind = EMBY_CMD_SEEK;
			cmd.seek_secs = embyremote_ticks_to_secs(msg.seek_position_ticks);
		}
		if (cmd.kind != EMBY_CMD_NONE) {
			push_cmd(&cmd);
		}
		break;
	}

	case EMBY_MSG_GENERAL_COMMAND: {
		embyremote_cmd_t cmd;
		memset(&cmd, 0, sizeof(cmd));
		if (strcmp(msg.general_name, "SetVolume") == 0 && msg.has_volume_arg) {
			cmd.kind = EMBY_CMD_SET_VOLUME;
			cmd.volume = msg.volume_arg;
		} else if (strcmp(msg.general_name, "VolumeUp") == 0) {
			cmd.kind = EMBY_CMD_VOLUME_UP;
		} else if (strcmp(msg.general_name, "VolumeDown") == 0) {
			cmd.kind = EMBY_CMD_VOLUME_DOWN;
		} else if (strcmp(msg.general_name, "Mute") == 0) {
			cmd.kind = EMBY_CMD_MUTE;
		} else if (strcmp(msg.general_name, "Unmute") == 0) {
			cmd.kind = EMBY_CMD_UNMUTE;
		} else if (strcmp(msg.general_name, "ToggleMute") == 0) {
			cmd.kind = EMBY_CMD_TOGGLE_MUTE;
		} else if (strcmp(msg.general_name, "SetRepeatMode") == 0) {
			cmd.kind = EMBY_CMD_SET_REPEAT;
			cmd.repeat_mode = embyremote_from_repeat_mode(msg.repeat_mode_arg);
		} else if (strcmp(msg.general_name, "SetShuffleQueue") == 0) {
			cmd.kind = EMBY_CMD_SET_SHUFFLE;
			cmd.shuffle = msg.shuffle_arg;
		}
		if (cmd.kind != EMBY_CMD_NONE) {
			push_cmd(&cmd);
		}
		break;
	}

	default:
		break;
	}

	embyremote_free_message(&msg);
}

static void ws_on_closed(const char *reason, void *user) {
	ws_ctx_t *ctx = user;
	printf("embyremote: WebSocket closed: %s\n", reason ? reason : "closed");
	if (gen_is_current(ctx->gen) && emby_logged_in() && emby_remote_enabled()) {
		set_state(EMBY_REMOTE_CONNECTING);
	}
}

static bool network_available(void) {
#ifdef HOST_BUILD
	return true;
#else
	wifi_status_t st;
	wifi_get_status(&st);
	return st.state == WIFI_STATE_CONNECTED && st.ip[0] != '\0';
#endif
}

static void sleep_interruptible(unsigned gen, int ms) {
	for (int waited = 0; waited < ms && gen_is_current(gen); waited += 200) {
		usleep(200 * 1000);
	}
}

static void *ws_loop_main(void *arg) {
	unsigned my_gen = (unsigned)(uintptr_t)arg;
	thread_be_background("emby ws");

	static const int BACKOFF_MS[] = {2000, 5000, 15000, 30000};
	int attempt = 0;

	while (gen_is_current(my_gen) && emby_logged_in() && emby_remote_enabled()) {
		if (!network_available()) {
			if (gen_is_current(my_gen)) {
				set_state(EMBY_REMOTE_CONNECTING);
			}
			sleep_interruptible(my_gen, 2000);
			continue;
		}

		if (gen_is_current(my_gen)) {
			set_state(EMBY_REMOTE_CONNECTING);
		}

		// Register capabilities over HTTP BEFORE opening the WebSocket so Emby
		// already has an active authenticated session for this DeviceId when
		// /embywebsocket attaches (critical after a device reboot when no
		// AuthenticateByName call has run in this session).
		char pre_caps[512];
		if (embyremote_build_capabilities_json(emby_device_id(), pre_caps, sizeof(pre_caps))) {
			if (!emby_report_capabilities(pre_caps)) {
				fprintf(stderr, "embyremote: pre-connect capability registration failed: %s\n", emby_last_error());
			}
		}

		char ws_headers[768];
		emby_build_auth_headers(ws_headers, sizeof(ws_headers));

		ws_ctx_t ctx = {.gen = my_gen, .opened = false, .keepalive_ms = DEFAULT_KEEPALIVE_MS, .last_keepalive_ms = 0};
		embyws_callbacks_t cbs = {
			.on_open = ws_on_open,
			.on_message = ws_on_message,
			.on_tick = ws_on_tick,
			.on_closed = ws_on_closed,
		};

		embyws_t *ws = embyws_create(emby_address(), emby_token(), emby_device_id(), ws_headers, &cbs, &ctx);
		if (!ws) {
			sleep_interruptible(my_gen, 5000);
			continue;
		}

		pthread_mutex_lock(&svc_lock);
		bool current = (svc_gen == my_gen);
		if (current) {
			active_ws = ws;
		}
		pthread_mutex_unlock(&svc_lock);

		if (current) {
			embyws_run(ws);
		}

		pthread_mutex_lock(&svc_lock);
		if (active_ws == ws) {
			active_ws = NULL;
		}
		pthread_mutex_unlock(&svc_lock);
		embyws_destroy(ws);

		if (!gen_is_current(my_gen) || !emby_logged_in() || !emby_remote_enabled()) {
			break;
		}
		if (ctx.opened) {
			attempt = 0;
		}
		int idx = attempt < (int)(sizeof(BACKOFF_MS) / sizeof(BACKOFF_MS[0]))
					  ? attempt
					  : (int)(sizeof(BACKOFF_MS) / sizeof(BACKOFF_MS[0])) - 1;
		attempt++;
		sleep_interruptible(my_gen, BACKOFF_MS[idx]);
	}

	pthread_mutex_lock(&svc_lock);
	if (svc_gen == my_gen) {
		svc_running = false;
		svc_state = EMBY_REMOTE_OFF;
		svc_serial++;
	}
	pthread_mutex_unlock(&svc_lock);
	return NULL;
}

static void start_service(void) {
	pthread_mutex_lock(&svc_lock);
	if (svc_running) {
		pthread_mutex_unlock(&svc_lock);
		return;
	}
	unsigned gen = ++svc_gen;
	svc_state = EMBY_REMOTE_CONNECTING;
	svc_serial++;
	pthread_t tid;
	if (pthread_create(&tid, NULL, ws_loop_main, (void *)(uintptr_t)gen) == 0) {
		pthread_detach(tid);
		svc_running = true;
	} else {
		svc_state = EMBY_REMOTE_OFF;
	}
	pthread_mutex_unlock(&svc_lock);
}

static void stop_service(void) {
	pthread_mutex_lock(&svc_lock);
	svc_gen++;
	svc_running = false;
	embyws_t *ws = active_ws;
	active_ws = NULL;
	if (svc_state != EMBY_REMOTE_OFF) {
		svc_state = EMBY_REMOTE_OFF;
		svc_serial++;
	}
	pthread_mutex_unlock(&svc_lock);

	if (ws) {
		embyws_close(ws);
	}
}

void embyremote_init(void) {
	if (emby_logged_in() && emby_remote_enabled()) {
		start_service();
	}
}

void embyremote_sync(void) {
	if (emby_logged_in() && emby_remote_enabled()) {
		start_service();
	} else {
		stop_service();
	}
}

void embyremote_shutdown(void) {
	stop_service();

	// Best-effort Stopped notification if an Emby track was being reported.
	char payload[768] = "";
	pthread_mutex_lock(&pb_lock);
	if (pb_item_id[0] && emby_logged_in()) {
		embyremote_build_playback_info_json(pb_item_id, pb_session_id, pb_last_pos_ms, pb_last_dur_ms, true,
											pb_last_muted, pb_last_volume >= 0 ? pb_last_volume : 50,
											PLAYBACK_MODE_NORMAL, NULL, payload, sizeof(payload));
		pb_item_id[0] = '\0';
	}
	pthread_mutex_unlock(&pb_lock);
	if (payload[0]) {
		queue_report(REPORT_STOPPED, payload);
	}
}
