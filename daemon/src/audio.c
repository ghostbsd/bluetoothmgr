/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * audio.c - one virtual_oss per connected audio device. SPEC.md D1.
 */

#include <sys/types.h>

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>

#include "audio.h"

int
audio_type(const char *type)
{

	if (type == NULL)
		return (0);
	return (strcmp(type, "headset") == 0 || strcmp(type, "headphones") == 0 ||
	    strcmp(type, "speaker") == 0);
}

pid_t
audio_spawn(const char *alias, int *log_fd)
{
	posix_spawn_file_actions_t	 actions;
	posix_spawnattr_t		 attributes;
	sigset_t			 default_signals;
	char				 playback[64];
	char				 device[64];
	char				 mixer[64];
	char				*argv[24];
	char				*envp[3];
	pid_t				 pid;
	int				 pipe_fds[2];
	int				 argc;
	int				 error;

	(void)snprintf(playback, sizeof(playback), "/dev/bluetooth/%s", alias);
	(void)snprintf(device, sizeof(device), "dsp_%s", alias);
	(void)snprintf(mixer, sizeof(mixer), "mixer_%s", alias);

	/* D1.3: 16-bit, the only format the Bluetooth backend takes. */
	argc = 0;
	argv[argc++] = (char *)"virtual_oss";
	argv[argc++] = (char *)"-S";
	argv[argc++] = (char *)"-C";
	argv[argc++] = (char *)"2";
	argv[argc++] = (char *)"-c";
	argv[argc++] = (char *)"2";
	argv[argc++] = (char *)"-r";
	argv[argc++] = (char *)"48000";
	argv[argc++] = (char *)"-b";
	argv[argc++] = (char *)"16";
	argv[argc++] = (char *)"-s";
	argv[argc++] = (char *)"8ms";
	argv[argc++] = (char *)"-i";
	argv[argc++] = (char *)"8";
	argv[argc++] = (char *)"-R";
	argv[argc++] = (char *)"/dev/null";
	argv[argc++] = (char *)"-P";
	argv[argc++] = playback;
	argv[argc++] = (char *)"-d";
	argv[argc++] = device;
	argv[argc++] = (char *)"-T";
	argv[argc++] = mixer;
	argv[argc] = NULL;

	/*
	 * Line buffered, as stdbuf(1) does it: a virtual_oss killed by a signal
	 * loses what a full buffer still holds, and that is the line we need.
	 */
	envp[0] = (char *)"LD_PRELOAD=/usr/lib/libstdbuf.so";
	envp[1] = (char *)"_STDBUF_O=L";
	envp[2] = NULL;

	if (pipe2(pipe_fds, O_CLOEXEC) < 0)
		return (-1);

	/* Returns an error number rather than setting errno. */
	error = posix_spawn_file_actions_init(&actions);
	if (error != 0) {
		(void)close(pipe_fds[0]);
		(void)close(pipe_fds[1]);
		errno = error;
		return (-1);
	}
	error = posix_spawnattr_init(&attributes);
	if (error != 0) {
		posix_spawn_file_actions_destroy(&actions);
		(void)close(pipe_fds[0]);
		(void)close(pipe_fds[1]);
		errno = error;
		return (-1);
	}

	/* The daemon ignores these, and an ignored signal stays ignored across exec. */
	(void)sigemptyset(&default_signals);
	(void)sigaddset(&default_signals, SIGTERM);
	(void)sigaddset(&default_signals, SIGINT);
	(void)sigaddset(&default_signals, SIGHUP);
	(void)sigaddset(&default_signals, SIGPIPE);
	error = posix_spawnattr_setsigdefault(&attributes, &default_signals);
	if (error == 0)
		error = posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSIGDEF);
	if (error == 0)
		error = posix_spawn_file_actions_addopen(&actions, 0, "/dev/null", O_RDONLY, 0);
	/* dup2 clears close-on-exec on the copies, so only 1 and 2 reach virtual_oss. */
	if (error == 0)
		error = posix_spawn_file_actions_adddup2(&actions, pipe_fds[1], 1);
	if (error == 0)
		error = posix_spawn_file_actions_adddup2(&actions, pipe_fds[1], 2);
	/* The HCI listener is not close-on-exec, virtual_oss must not get it. */
	if (error == 0)
		error = posix_spawn_file_actions_addclosefrom_np(&actions, 3);
	if (error == 0)
		error = posix_spawn(&pid, "/usr/sbin/virtual_oss", &actions, &attributes, argv, envp);
	posix_spawnattr_destroy(&attributes);
	posix_spawn_file_actions_destroy(&actions);
	(void)close(pipe_fds[1]);
	if (error == 0 && fcntl(pipe_fds[0], F_SETFL, O_NONBLOCK) < 0)
		error = errno;
	if (error != 0) {
		(void)close(pipe_fds[0]);
		errno = error;
		return (-1);
	}

	*log_fd = pipe_fds[0];
	return (pid);
}

/* One complete line, or a full buffer, to syslog. */
static void
log_flush(struct audio_stream *stream)
{

	if (stream->log_length == 0)
		return;
	stream->log_line[stream->log_length] = '\0';
	syslog(LOG_NOTICE, "virtual_oss for %s: %s", stream->alias, stream->log_line);
	stream->log_length = 0;
}

int
audio_log_read(struct audio_stream *stream)
{
	char	 chunk[512];
	ssize_t	 count;
	ssize_t	 chunk_index;

	for (;;) {
		count = read(stream->log_fd, chunk, sizeof(chunk));
		if (count < 0 && errno == EINTR)
			continue;
		if (count < 0 && errno == EAGAIN)
			return (0);
		if (count <= 0) {
			log_flush(stream);
			return (-1);
		}

		for (chunk_index = 0; chunk_index < count; chunk_index++) {
			if (chunk[chunk_index] == '\n') {
				log_flush(stream);
				continue;
			}
			stream->log_line[stream->log_length++] = chunk[chunk_index];
			if (stream->log_length == AUDIO_LOG_LINE - 1)
				log_flush(stream);
		}
	}
}

struct audio_stream *
audio_free_entry(struct audio_table *table)
{
	int	index;

	for (index = 0; index < AUDIO_MAX; index++) {
		if (!table->streams[index].used)
			return (&table->streams[index]);
	}
	return (NULL);
}

struct audio_stream *
audio_find(struct audio_table *table, const bdaddr_t *address)
{
	int	index;

	for (index = 0; index < AUDIO_MAX; index++) {
		if (table->streams[index].used && bdaddr_same(&table->streams[index].address, address))
			return (&table->streams[index]);
	}
	return (NULL);
}

struct audio_stream *
audio_find_pid(struct audio_table *table, pid_t pid)
{
	int	index;

	for (index = 0; index < AUDIO_MAX; index++) {
		if (table->streams[index].used && table->streams[index].pid == pid)
			return (&table->streams[index]);
	}
	return (NULL);
}

struct audio_stream *
audio_find_device(struct audio_table *table, const char *device)
{
	int	index;

	if (strncmp(device, "dsp_", 4) != 0)
		return (NULL);

	for (index = 0; index < AUDIO_MAX; index++) {
		if (table->streams[index].used && strcmp(table->streams[index].alias, device + 4) == 0)
			return (&table->streams[index]);
	}
	return (NULL);
}

void
audio_stop(struct audio_stream *stream)
{

	(void)kill(stream->pid, SIGTERM);
	stream->stopping = 1;
}

struct audio_stream *
audio_find_log(struct audio_table *table, int log_fd)
{
	int	index;

	for (index = 0; index < AUDIO_MAX; index++) {
		if (table->streams[index].used && table->streams[index].log_fd == log_fd)
			return (&table->streams[index]);
	}
	return (NULL);
}

void
audio_forget(struct audio_stream *stream)
{

	if (stream->log_fd >= 0)
		(void)close(stream->log_fd);
	memset(stream, 0, sizeof(*stream));
	stream->log_fd = -1;
}
