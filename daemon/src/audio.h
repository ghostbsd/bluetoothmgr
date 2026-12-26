/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * audio.h - one virtual_oss per connected audio device. SPEC.md D1.
 */

#ifndef BTMGRD_AUDIO_H_
#define	BTMGRD_AUDIO_H_

#include <sys/types.h>

#include <time.h>

#include "btmgr.h"

#define	AUDIO_MAX	8

/* The longest virtual_oss output line logged whole; longer ones are split. */
#define	AUDIO_LOG_LINE	256

struct audio_stream {
	int		 used;
	bdaddr_t	 address;
	char		 alias[BTMGR_NAME_SIZE];
	pid_t		 pid;		/* 0 once virtual_oss has exited */
	int		 stopping;	/* SIGTERM sent, waiting for the exit */
	int		 hang_up;	/* D1.12: a disconnect waits for the exit */
	time_t		 hang_up_at;	/* D1.12: when its Disconnect goes out, 0 when none waits */
	int		 announced;	/* audio_added was sent */
	int		 log_fd;	/* virtual_oss output, -1 when closed */
	int		 log_length;
	char		 log_line[AUDIO_LOG_LINE];
};

struct audio_table {
	struct audio_stream	streams[AUDIO_MAX];
};

/* D1.1: headset, headphones or speaker. */
int	audio_type(const char *type);

/*
 * Starts virtual_oss for alias without waiting. Returns its pid, or -1 with errno set.
 * *log_fd gets the non-blocking read end of its stdout and stderr.
 */
pid_t	audio_spawn(const char *alias, int *log_fd);

/* Sends each complete line of virtual_oss output to syslog. -1 once the pipe is closed. */
int	audio_log_read(struct audio_stream *stream);

/* A free entry, or NULL when the table is full. */
struct audio_stream *audio_free_entry(struct audio_table *table);
struct audio_stream *audio_find(struct audio_table *table, const bdaddr_t *address);
struct audio_stream *audio_find_pid(struct audio_table *table, pid_t pid);
struct audio_stream *audio_find_log(struct audio_table *table, int log_fd);

/* The stream whose device node is named device, such as dsp_speaker. */
struct audio_stream *audio_find_device(struct audio_table *table, const char *device);

/* Sends SIGTERM. The entry stays until the exit is reaped. */
void	audio_stop(struct audio_stream *stream);

/* Closes the output pipe, which also drops its kqueue event, and frees the entry. */
void	audio_forget(struct audio_stream *stream);

#endif /* !BTMGRD_AUDIO_H_ */
