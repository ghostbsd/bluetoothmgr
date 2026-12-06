/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * audio.h - one virtual_oss per connected audio device. SPEC.md D1.
 */

#ifndef BTMGRD_AUDIO_H_
#define	BTMGRD_AUDIO_H_

#include <sys/types.h>

#include "btmgr.h"

#define	AUDIO_MAX	8

struct audio_stream {
	int		 used;
	bdaddr_t	 address;
	char		 alias[BTMGR_NAME_SIZE];
	pid_t		 pid;		/* 0 once virtual_oss has exited */
	int		 stopping;	/* SIGTERM sent, waiting for the exit */
	int		 announced;	/* audio_added was sent */
};

struct audio_table {
	struct audio_stream	streams[AUDIO_MAX];
};

/* D1.1: headset, headphones or speaker. */
int	audio_type(const char *type);

/* Starts virtual_oss for alias without waiting. Returns its pid, or -1 with errno set. */
pid_t	audio_spawn(const char *alias);

/* A free entry, or NULL when the table is full. */
struct audio_stream *audio_free_entry(struct audio_table *table);
struct audio_stream *audio_find(struct audio_table *table, const bdaddr_t *address);
struct audio_stream *audio_find_pid(struct audio_table *table, pid_t pid);

/* The stream whose device node is named device, such as dsp_JBL_Flip_4. */
struct audio_stream *audio_find_device(struct audio_table *table, const char *device);

/* Sends SIGTERM. The entry stays until the exit is reaped. */
void	audio_stop(struct audio_stream *stream);
void	audio_forget(struct audio_stream *stream);

#endif /* !BTMGRD_AUDIO_H_ */
