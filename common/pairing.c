/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * pairing.c - the A6 ordering constraint. See pairing.h for the sequence and
 * for why it is split across an asynchronous gap.
 */

#include <sys/cdefs.h>

#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "btaddr.h"
#include "hcsecd.h"
#include "hosts.h"
#include "pairing.h"
#include "paths.h"
#include "safefile.h"
#include "sanitise.h"
#include "store.h"
#include "storefile.h"

/*
 * Must come after the system headers: it redefines malloc and friends. The
 * pragma says so to clang-include-cleaner, which sees no direct use of this
 * header because the use is macro replacement of malloc(), not a symbol.
 */
#include "memcheck.h"	/* IWYU pragma: keep */

static void	 trace_step(struct pair_report *report, const char *step);
static void	 set_detail(struct pair_report *report, const char *fmt, ...)
		     __printflike(2, 3);
static int	 write_text(const struct btmgr_paths *paths, const char *path,
		     mode_t mode, const char *text, struct pair_report *report);
static int	 undo_pairing(const struct btmgr_paths *paths,
		     const struct pair_state *state);

/* Append one step to the trace, so ordering is assertable. */
static void
trace_step(struct pair_report *report, const char *step)
{
	size_t	 used;

	if (report == NULL)
		return;

	used = strlen(report->trace);
	(void)snprintf(report->trace + used, sizeof(report->trace) - used,
	    "%s%s", used > 0 ? "," : "", step);
}

static void
set_detail(struct pair_report *report, const char *fmt, ...)
{
	va_list	 ap;
	int	 saved;

	/* The first failure wins, so a key flush warning is never hidden. */
	if (report == NULL || report->detail[0] != '\0')
		return;

	saved = errno;
	va_start(ap, fmt);
	(void)vsnprintf(report->detail, sizeof(report->detail), fmt, ap);
	va_end(ap);
	errno = saved;
}

/* One config write under the A0 rules. Returns 0 on success or no-op. */
static int
write_text(const struct btmgr_paths *paths, const char *path, mode_t mode,
    const char *text, struct pair_report *report)
{
	char	 err[SAFEFILE_ERRLEN];
	int	 rc;

	rc = safefile_write(&paths->sf, path, mode, text, strlen(text),
	    err, sizeof(err));
	if (rc == SAFEFILE_ERROR) {
		set_detail(report, "%s: %s", path, err);
		return (-1);
	}

	return (0);
}

/* A6.4, hcsecd.conf first. Reads the files as they are now, so edits survive. */
static int
undo_pairing(const struct btmgr_paths *paths, const struct pair_state *state)
{
	struct hcsecd_db	*secd = NULL;
	struct hosts_db		*hosts = NULL;
	enum hcsecd_result	 secd_result;
	enum hosts_result	 hosts_result;
	char			*text = NULL;
	int			 rc = -1;

	/* An unreadable file would parse as empty and be written back empty. */
	text = safefile_read(paths->hcsecd, NULL);
	if (text == NULL)
		goto out;
	secd = hcsecd_parse(text);
	free(text);
	text = NULL;
	if (secd == NULL)
		goto out;
	/* KEPT: someone moved our marker, so the block stays (A0.4). */
	secd_result = hcsecd_remove(secd, state->address, 0);
	if (secd_result == HCSECD_ERROR || secd_result == HCSECD_KEPT)
		goto out;
	text = hcsecd_emit(secd, NULL);
	if (text == NULL || write_text(paths, paths->hcsecd, BTMGR_MODE_HCSECD,
	    text, NULL) != 0)
		goto out;
	free(text);
	text = NULL;

	if (state->hosts_added) {
		text = safefile_read(paths->hosts, NULL);
		if (text == NULL)
			goto out;
		hosts = hosts_parse(text);
		free(text);
		text = NULL;
		if (hosts == NULL)
			goto out;
		hosts_result = hosts_remove(hosts, state->address, 0);
		if (hosts_result == HOSTS_ERROR || hosts_result == HOSTS_KEPT)
			goto out;
		text = hosts_emit(hosts, NULL);
		if (text == NULL || write_text(paths, paths->hosts,
		    BTMGR_MODE_HOSTS, text, NULL) != 0)
			goto out;
	}

	rc = 0;
out:
	free(text);
	hcsecd_free(secd);
	hosts_free(hosts);

	return (rc);
}

int
pairing_is_paired(const struct btmgr_paths *paths, const uint8_t *address)
{
	struct hcsecd_db	*secd;
	char			*text;
	int			 paired;

	text = safefile_read(paths->hcsecd, NULL);
	secd = hcsecd_parse(text);
	free(text);
	if (secd == NULL)
		return (0);
	paired = hcsecd_has_block(secd, address);
	hcsecd_free(secd);

	return (paired);
}

enum pair_result
pairing_remove(const struct btmgr_paths *paths, const struct pair_ops *ops,
    const uint8_t *address, int force, struct pair_report *report)
{
	struct hcsecd_db	*secd = NULL;
	struct hosts_db		*hosts = NULL;
	struct store		*store = NULL;
	enum hcsecd_result	 secd_result;
	enum pair_result	 result = PAIR_ERROR;
	char			*text = NULL;

	if (report != NULL)
		memset(report, 0, sizeof(*report));

	text = safefile_read(paths->hcsecd, NULL);
	if (text == NULL) {
		set_detail(report, "could not read %s", paths->hcsecd);
		goto out;
	}
	secd = hcsecd_parse(text);
	free(text);
	text = NULL;
	if (secd == NULL)
		goto out;
	secd_result = hcsecd_remove(secd, address, force);
	if (secd_result == HCSECD_KEPT || secd_result == HCSECD_REFUSED) {
		trace_step(report, "secd-refused");
		set_detail(report, "the block was not written by BluetoothMgr");
		result = PAIR_REFUSED;
		goto out;
	}
	if (secd_result == HCSECD_ERROR)
		goto out;

	/* hcsecd.conf is written last, so a failed step leaves the device paired and a retry finishes. */
	/* Only an alias we wrote goes, unless forced (B4.10). */
	text = safefile_read(paths->hosts, NULL);
	if (text != NULL) {
		hosts = hosts_parse(text);
		free(text);
		text = NULL;
		if (hosts == NULL ||
		    hosts_remove(hosts, address, force) == HOSTS_ERROR)
			goto out;
		text = hosts_emit(hosts, NULL);
		if (text == NULL || write_text(paths, paths->hosts,
		    BTMGR_MODE_HOSTS, text, report) != 0)
			goto out;
		free(text);
		text = NULL;
		trace_step(report, "hosts");
	}

	store = store_load(paths);
	if (store == NULL)
		goto out;
	switch (store_remove(store, address)) {
	case STORE_ERROR:
		goto out;
	case STORE_CHANGED:
		text = store_emit(store, NULL);
		if (text == NULL || write_text(paths, paths->store,
		    BTMGR_MODE_STORE, text, report) != 0)
			goto out;
		free(text);
		text = NULL;
		trace_step(report, "store");
		break;
	default:
		break;
	}

	text = hcsecd_emit(secd, NULL);
	if (text == NULL || write_text(paths, paths->hcsecd, BTMGR_MODE_HCSECD,
	    text, report) != 0)
		goto out;
	trace_step(report, "secd");

	/* Not fatal: a stopped hcsecd reads the file when it starts. */
	if (ops->reload != NULL && ops->reload(ops->context) != 0)
		trace_step(report, "reload-failed");
	else
		trace_step(report, "reload");
	result = PAIR_DONE;

out:
	free(text);
	hcsecd_free(secd);
	hosts_free(hosts);
	store_free(store);

	return (result);
}

void
pairing_state_free(struct pair_state *state)
{

	if (state == NULL)
		return;

	memset(state, 0, sizeof(*state));
}

enum pair_result
pairing_begin(const struct btmgr_paths *paths, const struct pair_ops *ops,
    const uint8_t *address, const char *name, const char *pin,
    struct pair_state *state, struct pair_report *report)
{
	static const uint8_t	 default_address[] = HCSECD_DEFAULT_ADDRESS;
	struct hosts_db		*hosts = NULL;
	struct hcsecd_db	*secd = NULL;
	char			*hosts_text = NULL;
	char			*secd_text = NULL;
	char			 alias[BTMGR_ALIAS_BUFSZ];
	enum pair_result	 result = PAIR_ERROR;

	if (report != NULL)
		memset(report, 0, sizeof(*report));
	memset(state, 0, sizeof(*state));

	/*
	 * A8.2. Without hcsecd there is nobody to answer the PIN request or to
	 * persist the key, so pairing cannot succeed. Say so before touching a
	 * single file, rather than writing a block that will never be used.
	 */
	if (ops->hcsecd_running != NULL && !ops->hcsecd_running(ops->context)) {
		trace_step(report, "no-hcsecd");
		set_detail(report, "hcsecd is not running, so a link key "
		    "cannot be persisted; set hcsecd_enable in rc.conf");
		return (PAIR_NO_HCSECD);
	}

	/* Under a -r root nothing exists yet, and the first write needs it. */
	if (btmgr_paths_mkdirs(paths) != 0) {
		set_detail(report, "could not create the config directories");
		return (PAIR_ERROR);
	}

	memcpy(state->address, address, BTMGR_ADDRESS_LEN);

	hosts_text = safefile_read(paths->hosts, NULL);
	hosts = hosts_parse(hosts_text);
	free(hosts_text);
	hosts_text = NULL;
	secd_text = safefile_read(paths->hcsecd, NULL);
	secd = hcsecd_parse(secd_text);
	free(secd_text);
	secd_text = NULL;
	if (hosts == NULL || secd == NULL) {
		set_detail(report, "out of memory parsing the config files");
		goto out;
	}

	if (memcmp(address, default_address, BTMGR_ADDRESS_LEN) == 0) {
		trace_step(report, "secd-refused");
		set_detail(report, "that address is the hcsecd default entry");
		result = PAIR_REFUSED;
		goto out;
	}

	/* A6.7. Once paired, a device is not paired again until removed. */
	if (hcsecd_has_block(secd, address)) {
		trace_step(report, "already-paired");
		set_detail(report, "the device is already paired; remove it first");
		result = PAIR_ALREADY_PAIRED;
		goto out;
	}

	/* Rollback removes only what is new; a hosts record already there stays. */
	state->hosts_added = hosts_alias_for(hosts, address) == NULL;

	/* Step 1. A2 alias, unique against everything already in the file. */
	if (hosts_alloc_alias(hosts, name, address, alias, sizeof(alias)) != 0) {
		set_detail(report, "no alias available for this device");
		goto out;
	}
	trace_step(report, "alias");

	/* Step 2. The alias into /etc/bluetooth/hosts. */
	if (hosts_set(hosts, address, alias, 0) == HOSTS_ERROR) {
		set_detail(report, "could not record the alias");
		goto out;
	}
	/* The user's own record is kept, so take whichever alias is there. */
	(void)strlcpy(state->alias, hosts_alias_for(hosts, address),
	    sizeof(state->alias));
	hosts_text = hosts_emit(hosts, NULL);
	if (hosts_text == NULL)
		goto out;
	if (write_text(paths, paths->hosts, BTMGR_MODE_HOSTS, hosts_text,
	    report) != 0)
		goto rollback;
	trace_step(report, "hosts");

	/*
	 * Step 3. The block in hcsecd.conf, with the PIN. A1.2.4: this must
	 * exist before pairing or get_key() discards the learned key.
	 */
	if (hcsecd_set(secd, address,
	    &(struct hcsecd_entry){ .name = name, .pin = pin }, 0) ==
	    HCSECD_ERROR) {
		set_detail(report, "could not build the hcsecd.conf block");
		goto rollback;
	}
	secd_text = hcsecd_emit(secd, NULL);
	if (secd_text == NULL)
		goto rollback;
	if (write_text(paths, paths->hcsecd, BTMGR_MODE_HCSECD, secd_text,
	    report) != 0)
		goto rollback;
	trace_step(report, "secd");

	/*
	 * Step 4. A8.1 reload, and A6.3: if it fails we MUST NOT go on to step
	 * 5, because hcsecd is still answering from its old configuration.
	 */
	if (ops->reload != NULL && ops->reload(ops->context) != 0) {
		trace_step(report, "reload-failed");
		set_detail(report, "the hcsecd reload failed; not pairing");
		goto rollback;
	}
	trace_step(report, "reload");

	state->active = 1;
	result = PAIR_PARKED;
	goto out;

rollback:
	if (undo_pairing(paths, state) == 0) {
		if (report != NULL)
			report->rolled_back = 1;
		trace_step(report, "rollback");
		if (ops->reload != NULL)
			(void)ops->reload(ops->context);
	} else
		trace_step(report, "rollback-failed");

out:
	free(hosts_text);
	free(secd_text);
	hosts_free(hosts);
	hcsecd_free(secd);

	if (result != PAIR_PARKED)
		pairing_state_free(state);

	return (result);
}

enum pair_result
pairing_complete(const struct btmgr_paths *paths, const struct pair_ops *ops,
    struct pair_state *state, const char *name, const char *type, int64_t now,
    struct pair_report *report)
{
	struct store		*store = NULL;
	char			*text = NULL;

	if (report != NULL)
		memset(report, 0, sizeof(*report));

	if (!state->active) {
		set_detail(report, "no pairing is parked for this device");
		return (PAIR_ERROR);
	}

	trace_step(report, "key");

	/*
	 * A6 step 6. hcsecd writes keys to disk only on SIGHUP and on clean
	 * shutdown, so without this reload a panic loses the key we just
	 * learned. This is the one reload that is correct AFTER step 5.
	 */
	if (ops->reload != NULL && ops->reload(ops->context) != 0) {
		trace_step(report, "flush-failed");
		set_detail(report, "the key was learned but 'service hcsecd "
		    "reload' failed, so it may not be on disk yet");
		/* Not fatal: the key is in hcsecd's memory. Carry on to A4. */
	} else
		trace_step(report, "flush");

	/* Step 7. The device is paired: a failure here only loses metadata. */
	store = store_load(paths);
	if (store == NULL || store_set(store, state->address, name, state->alias,
	    type, now) == STORE_ERROR) {
		set_detail(report, "could not record the device");
		goto out;
	}
	text = store_emit(store, NULL);
	if (text == NULL) {
		set_detail(report, "could not encode devices.json");
		goto out;
	}
	if (btmgr_paths_mkdirs(paths) != 0) {
		set_detail(report, "could not create the config directories");
		goto out;
	}
	if (write_text(paths, paths->store, BTMGR_MODE_STORE, text,
	    report) == 0)
		trace_step(report, "store");

out:
	free(text);
	store_free(store);
	pairing_state_free(state);

	return (PAIR_DONE);
}

enum pair_result
pairing_abort(const struct btmgr_paths *paths, const struct pair_ops *ops,
    struct pair_state *state, struct pair_report *report)
{
	int	 ok;

	if (report != NULL)
		memset(report, 0, sizeof(*report));

	if (!state->active) {
		set_detail(report, "no pairing is parked for this device");
		return (PAIR_ERROR);
	}

	trace_step(report, "abort");

	ok = undo_pairing(paths, state) == 0;

	if (ok) {
		if (report != NULL)
			report->rolled_back = 1;
		trace_step(report, "rollback");
		if (ops->reload != NULL)
			(void)ops->reload(ops->context);
	} else {
		trace_step(report, "rollback-failed");
		set_detail(report, "could not restore the config files");
	}

	pairing_state_free(state);

	return (ok ? PAIR_DONE : PAIR_ERROR);
}
