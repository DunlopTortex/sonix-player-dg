#ifndef EMBYREMOTE_H
#define EMBYREMOTE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "src/system/playback/playlist.h"
#include "src/system/streaming/emby.h"

// Emby Remote Control ("Play On") session service and protocol.
//
// Maintains an Emby WebSocket connection so this player appears in Emby's
// "Play On" picker on phones and browsers, receives Play / Playstate /
// GeneralCommand messages, resolves remote item IDs to Emby tracks, and
// reports live playback state back to /emby/Sessions/Playing*.

typedef enum {
	EMBY_REMOTE_OFF = 0,
	EMBY_REMOTE_CONNECTING,
	EMBY_REMOTE_READY,
} embyremote_state_t;

// ---------------------------------------------------------------------------
// Pure protocol helpers (matching Orbit's EmbyRemoteProtocol, unit-tested)
// ---------------------------------------------------------------------------

typedef enum {
	EMBY_MSG_UNKNOWN = 0,
	EMBY_MSG_FORCE_KEEPALIVE,
	EMBY_MSG_PLAY,
	EMBY_MSG_PLAYSTATE,
	EMBY_MSG_GENERAL_COMMAND,
} embyremote_msg_type_t;

typedef struct {
	embyremote_msg_type_t type;
	int keepalive_secs;

	// Play
	char play_command[32]; // PlayNow, PlayNext, PlayLast, PlayInstantMix
	char **item_ids;
	int item_id_count;
	int start_index;
	long long start_position_ticks;

	// Playstate
	char playstate_command[32]; // Pause, Unpause, PlayPause, Stop, NextTrack, PreviousTrack, Seek
	long long seek_position_ticks;

	// GeneralCommand
	char general_name[32]; // SetVolume, VolumeUp, VolumeDown, Mute, Unmute, ToggleMute, SetRepeatMode, SetShuffleQueue
	int volume_arg;
	bool has_volume_arg;
	char repeat_mode_arg[32];
	bool shuffle_arg;
} embyremote_msg_t;

bool embyremote_build_capabilities_json(const char *device_id, char *out, size_t out_size);
void embyremote_build_keepalive_json(char *out, size_t out_size);
bool embyremote_build_playback_info_json(const char *item_id, const char *play_session_id, long long position_ms,
										 long long duration_ms, bool paused, bool muted, int volume_level,
										 playback_mode_t mode, const char *event_name, char *out, size_t out_size);

bool embyremote_parse_message(const char *json, embyremote_msg_t *out);
void embyremote_free_message(embyremote_msg_t *msg);

const char *embyremote_to_repeat_mode(playback_mode_t mode);
playback_mode_t embyremote_from_repeat_mode(const char *mode_str);
double embyremote_ticks_to_secs(long long ticks);

// ---------------------------------------------------------------------------
// Commands delivered to the GUI thread
// ---------------------------------------------------------------------------

typedef enum {
	EMBY_CMD_NONE = 0,
	EMBY_CMD_PLAY_TRACKS,
	EMBY_CMD_PAUSE,
	EMBY_CMD_UNPAUSE,
	EMBY_CMD_PLAY_PAUSE,
	EMBY_CMD_STOP,
	EMBY_CMD_NEXT,
	EMBY_CMD_PREV,
	EMBY_CMD_SEEK,
	EMBY_CMD_SET_VOLUME,
	EMBY_CMD_VOLUME_UP,
	EMBY_CMD_VOLUME_DOWN,
	EMBY_CMD_MUTE,
	EMBY_CMD_UNMUTE,
	EMBY_CMD_TOGGLE_MUTE,
	EMBY_CMD_SET_REPEAT,
	EMBY_CMD_SET_SHUFFLE,
} embyremote_cmd_kind_t;

typedef struct {
	embyremote_cmd_kind_t kind;

	// EMBY_CMD_PLAY_TRACKS (heap-allocated; freed by embyremote_cmd_free)
	emby_track_t *tracks;
	int track_count;
	char play_command[32];
	int start_index;
	double start_pos_secs;
	char play_session_id[64];

	// EMBY_CMD_SEEK
	double seek_secs;

	// EMBY_CMD_SET_VOLUME
	int volume;

	// EMBY_CMD_SET_REPEAT
	playback_mode_t repeat_mode;

	// EMBY_CMD_SET_SHUFFLE
	bool shuffle;
} embyremote_cmd_t;

// ---------------------------------------------------------------------------
// Service lifecycle & playback reporting
// ---------------------------------------------------------------------------

// Starts the remote control service if Emby is logged in and remote is enabled.
void embyremote_init(void);

// Reconciles the running service with emby_logged_in() and emby_remote_enabled().
void embyremote_sync(void);

// Stops the service cleanly (on exit/reboot/sign-out) without changing the
// persisted remote_enabled preference.
void embyremote_shutdown(void);

embyremote_state_t embyremote_state(void);
bool embyremote_active(void); // true when connecting or ready
unsigned embyremote_serial(void);

// Pops the next pending remote command for the GUI thread. Caller must call
// embyremote_cmd_free() when this returns true.
bool embyremote_take_command(embyremote_cmd_t *out);
void embyremote_cmd_free(embyremote_cmd_t *cmd);

// Snapshot of what the player is doing, published from the GUI tick.
typedef struct {
	char item_id[EMBY_ID_MAX]; // empty when not playing an Emby track
	double position_secs;
	double duration_secs;
	bool playing;
	bool paused;
	bool muted;
	int volume; // 0..100
	playback_mode_t mode;
} embyremote_playback_t;

// Non-blocking. Updates the active Emby playback state and queues HTTP
// Playing / Progress / Stopped notifications onto the background reporter.
void embyremote_publish_playback(const embyremote_playback_t *pb);

// Sets an explicit PlaySessionId (e.g. after receiving a remote Play command).
void embyremote_set_play_session(const char *session_id);

#endif /* EMBYREMOTE_H */
