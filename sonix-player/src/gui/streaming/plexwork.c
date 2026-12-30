#include "plexwork.h"

#include <pthread.h>
#include <unistd.h>

#include "src/gui/shell/gui.h"
#include "src/system/core/utils.h"

#define JOBS_MAX 8
#define POST_RETRY_US 50000

typedef struct {
	void (*work)(void *);
	void (*done)(void *);
	void *context;
} job_t;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ready = PTHREAD_COND_INITIALIZER;
static job_t jobs[JOBS_MAX];
static int head;
static int count;
static bool started;

static void *worker_main(void *arg) {
	(void)arg;
	thread_be_low_priority("plex worker");
	for (;;) {
		pthread_mutex_lock(&lock);
		while (count == 0) {
			pthread_cond_wait(&ready, &lock);
		}
		job_t job = jobs[head];
		head = (head + 1) % JOBS_MAX;
		count--;
		pthread_mutex_unlock(&lock);

		job.work(job.context);
		while (!gui_post(job.done, job.context)) {
			usleep(POST_RETRY_US);
		}
	}
	return NULL;
}

bool plexwork_run(void (*work)(void *context), void (*done)(void *context), void *context) {
	pthread_mutex_lock(&lock);
	if (!started) {
		pthread_t thread;
		started = pthread_create(&thread, NULL, worker_main, NULL) == 0;
		if (started) {
			pthread_detach(thread);
		}
	}
	bool queued = started && count < JOBS_MAX;
	if (queued) {
		jobs[(head + count) % JOBS_MAX] = (job_t){work, done, context};
		count++;
		pthread_cond_signal(&ready);
	}
	pthread_mutex_unlock(&lock);
	return queued;
}
