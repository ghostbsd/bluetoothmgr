/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * btmgr-pairtest - verification for common/pairing.c. SPEC.md A6, A8.
 *
 * A6 is an ordering rule, so what matters is the sequence of steps and the
 * behaviour of every abort path. Both are checkable without a radio: the
 * sequence is asserted against the report's trace, and reload is a fake that
 * can be made to fail on demand. Runs against a scratch directory under a
 * rooted btmgr_paths, so it writes real files but never /etc.
 *
 * What this cannot cover is a real Link_Key_Notification arriving, which is the
 * hardware check in PLAN.md M3b.
 *
 * Exits 0 when every check passes, 1 otherwise.
 */

#include <sys/stat.h>

#include <errno.h>
#include <fts.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "btaddr.h"
#include "hcsecd.h"
#include "pairing.h"
#include "paths.h"
#include "safefile.h"
#include "store.h"
#include "storefile.h"

/* Must come after the system headers: it redefines malloc and friends. */
#include "memcheck.h"	/* IWYU pragma: keep */

static int	 failures;
static int	 checks;

static void	 ok(int cond, const char *fmt, ...) __printflike(2, 3);
static void	 eq(const char *got, const char *want, const char *what);
static void	 rm_rf(const char *path);
static void	 test_bare_root(const char *scratch);
static void	 scratch_paths(struct btmgr_paths *paths, const char *root);
static char	*slurp(const char *path);

/* A documentation address, in bdaddr_t storage order. */
static const uint8_t	 speaker_address[6] = { 0x02, 0x22, 0x11, 0xcc, 0xbb, 0xaa };
static const uint8_t	 default_address[6] = { 0, 0, 0, 0, 0, 0 };

/*
 * The fake service control. reload_fails makes step 4 fail, which is the A6.3
 * path; running = 0 is the A8.2 path. reloads counts the calls so A6 step 6 can
 * be checked: one reload in begin, a second in complete.
 */
struct fake {
	int	 reloads;
	int	 reload_fails;
	int	 running;
};

static int
fake_reload(void *context)
{
	struct fake	*f = context;

	f->reloads++;

	return (f->reload_fails ? -1 : 0);
}

static int
fake_running(void *context)
{
	struct fake	*f = context;

	return (f->running);
}

static void
ok(int cond, const char *fmt, ...)
{
	va_list	 ap;

	checks++;
	va_start(ap, fmt);
	if (cond) {
		(void)fputs("ok   ", stdout);
	} else {
		(void)fputs("FAIL ", stdout);
		failures++;
	}
	vprintf(fmt, ap);
	putchar('\n');
	va_end(ap);
}

static void
eq(const char *got, const char *want, const char *what)
{
	int	 same;

	if (got == NULL) {
		ok(0, "%s (got NULL)", what);
		return;
	}
	same = strcmp(got, want) == 0;
	ok(same, "%s%s%s%s", what, same ? "" : " (got \"",
	    same ? "" : got, same ? "" : "\")");
}

static void
rm_rf(const char *path)
{
	char	*argv[2];
	FTS	*fts;
	FTSENT	*ent;

	argv[0] = (char *)path;
	argv[1] = NULL;

	fts = fts_open(argv, FTS_PHYSICAL | FTS_NOSTAT, NULL);
	if (fts == NULL)
		return;

	for (;;) {
		ent = fts_read(fts);
		if (ent == NULL)
			break;
		if (ent->fts_info == FTS_DP)
			(void)rmdir(ent->fts_path);
		else if (ent->fts_info != FTS_D)
			(void)unlink(ent->fts_path);
	}

	(void)fts_close(fts);
}

/* Read a file, or "" when it is absent, so comparisons are easy. */
static char *
slurp(const char *path)
{
	char	*text = safefile_read(path, NULL);

	if (text == NULL) {
		text = malloc(1);
		if (text != NULL)
			text[0] = '\0';
	}

	return (text);
}

/*
 * A fresh sandbox per test, with the base system's hosts and hcsecd.conf in it,
 * so each case starts from the same known bytes.
 */
static const char	 hosts_seed[] =
"# Bluetooth Host Database\n"
"0a:bb:cc:11:22:01    headphones\n";

static const char	 secd_seed[] =
"# HCI security daemon configuration file\n"
"device {\n"
"\tbdaddr\t00:00:00:00:00:00;\n"
"\tname\t\"Default entry\";\n"
"\tkey\tnokey;\n"
"\tpin\tnopin;\n"
"}\n";

/* The real layout under a scratch directory, so a test never touches /etc. */
static void
scratch_paths(struct btmgr_paths *paths, const char *root)
{

	memset(paths, 0, sizeof(*paths));
	(void)snprintf(paths->hosts, sizeof(paths->hosts), "%s%s", root, BTMGR_HOSTS);
	(void)snprintf(paths->hcsecd, sizeof(paths->hcsecd), "%s%s", root, BTMGR_HCSECD_CONF);
	(void)snprintf(paths->store, sizeof(paths->store), "%s%s", root, BTMGR_STORE);
	(void)snprintf(paths->storedir, sizeof(paths->storedir), "%s%s", root, BTMGR_STOREDIR);
	safefile_init(&paths->sf, 0);
}

static int
seed(const char *scratch, const char *label, struct btmgr_paths *paths)
{
	char	 root[PATH_MAX];
	char	 err[SAFEFILE_ERRLEN];

	(void)snprintf(root, sizeof(root), "%s/%s", scratch, label);

	scratch_paths(paths, root);
	if (btmgr_paths_mkdirs(paths) != 0)
		return (-1);

	if (safefile_write(&paths->sf, paths->hosts, BTMGR_MODE_HOSTS,
	    hosts_seed, strlen(hosts_seed), err, sizeof(err)) ==
	    SAFEFILE_ERROR)
		return (-1);
	if (safefile_write(&paths->sf, paths->hcsecd, BTMGR_MODE_HCSECD,
	    secd_seed, strlen(secd_seed), err, sizeof(err)) ==
	    SAFEFILE_ERROR)
		return (-1);

	return (0);
}

/* A6, the happy path, and the order it happened in. */
static void
test_order(const char *scratch)
{
	struct btmgr_paths	 paths;
	struct pair_state	 state;
	struct pair_report	 report;
	struct fake		 fake = { 0, 0, 1 };
	struct pair_ops		 ops = { fake_reload, fake_running, &fake };
	char			*text;

	printf("\nA6 the ordering, happy path\n");

	if (seed(scratch, "order", &paths) != 0) {
		ok(0, "could not seed the sandbox");
		return;
	}

	ok(pairing_begin(&paths, &ops, speaker_address, "Soundbar X900", "0000",
	    &state, &report) == PAIR_PARKED, "begin parks the pairing");
	eq(report.trace, "alias,hosts,secd,reload",
	    "and did alias, hosts, hcsecd.conf, reload, in that order");
	ok(fake.reloads == 1, "with exactly one reload before pairing");

	/* A6.1: the block must be on disk before the caller connects. */
	text = slurp(paths.hcsecd);
	ok(strstr(text, "aa:bb:cc:11:22:02") != NULL,
	    "the block is in hcsecd.conf before step 5, which is A6.1");
	ok(strstr(text, "\"Soundbar X900\"") != NULL, "carrying the name");
	ok(strstr(text, "\tpin\t\"0000\";") != NULL, "and the PIN");
	free(text);

	text = slurp(paths.hosts);
	ok(strstr(text, "\tSoundbar_X9\n") != NULL,
	    "and the alias is in hosts, sanitised");
	ok(strstr(text, "headphones") != NULL,
	    "while the record that was already there survives");
	free(text);

	/* Steps 6 and 7. */
	ok(pairing_complete(&paths, &ops, &state, "Soundbar X900", "speaker",
	    1000, &report) == PAIR_DONE, "complete finishes the sequence");
	eq(report.trace, "key,flush,store",
	    "doing the A6 step 6 reload, then devices.json");
	ok(fake.reloads == 2, "so two reloads in total, one each side of pairing");

	text = slurp(paths.store);
	ok(strstr(text, "aa:bb:cc:11:22:02") != NULL, "the device is recorded");
	ok(strstr(text, "\"speaker\"") != NULL, "with its type");
	ok(strstr(text, "\"Soundbar_X9\"") != NULL,
	    "and the same alias as hosts, so the two files agree");
	ok(strstr(text, "0000") == NULL,
	    "and A4.1 holds: the PIN is not in devices.json");
	free(text);
}

/* pairing_begin() must create its own directories; seed() hides that elsewhere. */
static void
test_bare_root(const char *scratch)
{
	struct btmgr_paths	 paths;
	struct pair_state	 state;
	struct pair_report	 report;
	struct fake		 fake = { 0, 0, 1 };
	struct pair_ops		 ops = { fake_reload, fake_running, &fake };
	char			 root[PATH_MAX];
	char			*text;

	printf("\npairing_begin creates its own directories\n");

	(void)snprintf(root, sizeof(root), "%s/bare", scratch);

	scratch_paths(&paths, root);

	ok(pairing_begin(&paths, &ops, speaker_address, "Soundbar X900", "0000",
	    &state, &report) == PAIR_PARKED,
	    "begin parks even though no directory existed");
	eq(report.trace, "alias,hosts,secd,reload", "having done every step");

	text = slurp(paths.hosts);
	ok(strstr(text, "\tSoundbar_X9\n") != NULL, "hosts was written");
	free(text);

	text = slurp(paths.hcsecd);
	ok(strstr(text, "aa:bb:cc:11:22:02") != NULL, "so was hcsecd.conf");
	free(text);

	pairing_state_free(&state);
}

/* A6.3: if the reload fails we MUST NOT pair, and MUST roll back. */
static void
test_reload_failure(const char *scratch)
{
	struct btmgr_paths	 paths;
	struct pair_state	 state;
	struct pair_report	 report;
	struct fake		 fake = { 0, 1, 1 };
	struct pair_ops		 ops = { fake_reload, fake_running, &fake };
	char			*hosts_after, *secd_after;

	printf("\nA6.3 a failed reload aborts and rolls back\n");

	if (seed(scratch, "reloadfail", &paths) != 0) {
		ok(0, "could not seed the sandbox");
		return;
	}

	ok(pairing_begin(&paths, &ops, speaker_address, "Soundbar X900", "0000",
	    &state, &report) == PAIR_ERROR, "begin reports failure");
	ok(strstr(report.trace, "reload-failed") != NULL,
	    "the trace names the failed reload");
	ok(strstr(report.trace, "rollback") != NULL, "and the rollback");
	ok(report.rolled_back == 1, "which is reported as having happened");

	/* A6.4: both files back to the bytes they had. */
	hosts_after = slurp(paths.hosts);
	secd_after = slurp(paths.hcsecd);
	eq(hosts_after, hosts_seed, "hosts is byte-identical to before");
	eq(secd_after, secd_seed, "and so is hcsecd.conf");
	free(hosts_after);
	free(secd_after);

	ok(!state.active, "and no pairing is left parked");
}

/* A8.2: hcsecd not running is its own condition, and nothing is written. */
static void
test_no_hcsecd(const char *scratch)
{
	struct btmgr_paths	 paths;
	struct pair_state	 state;
	struct pair_report	 report;
	struct fake		 fake = { 0, 0, 0 };
	struct pair_ops		 ops = { fake_reload, fake_running, &fake };
	char			*hosts_after, *secd_after;

	printf("\nA8.2 hcsecd not running\n");

	if (seed(scratch, "nohcsecd", &paths) != 0) {
		ok(0, "could not seed the sandbox");
		return;
	}

	ok(pairing_begin(&paths, &ops, speaker_address, "Soundbar X900", "0000",
	    &state, &report) == PAIR_NO_HCSECD,
	    "begin reports PAIR_NO_HCSECD, not a generic failure");
	eq(report.trace, "no-hcsecd", "and does nothing else");
	ok(fake.reloads == 0, "no reload is attempted");
	ok(strstr(report.detail, "hcsecd_enable") != NULL,
	    "and the detail says how to fix it");

	hosts_after = slurp(paths.hosts);
	secd_after = slurp(paths.hcsecd);
	eq(hosts_after, hosts_seed, "hosts is untouched");
	eq(secd_after, secd_seed, "and so is hcsecd.conf");
	free(hosts_after);
	free(secd_after);
}

/* A1.2.1: the default entry is never ours, so pairing it is refused. */
static void
test_default_entry(const char *scratch)
{
	struct btmgr_paths	 paths;
	struct pair_state	 state;
	struct pair_report	 report;
	struct fake		 fake = { 0, 0, 1 };
	struct pair_ops		 ops = { fake_reload, fake_running, &fake };
	char			*secd_after;

	printf("\nA1.2.1 the default entry is refused\n");

	if (seed(scratch, "default_address", &paths) != 0) {
		ok(0, "could not seed the sandbox");
		return;
	}

	ok(pairing_begin(&paths, &ops, default_address, "Nope", NULL, &state,
	    &report) == PAIR_REFUSED, "begin refuses 00:00:00:00:00:00");
	ok(report.rolled_back == 0, "before writing anything");

	secd_after = slurp(paths.hcsecd);
	eq(secd_after, secd_seed, "leaving hcsecd.conf as it was");
	free(secd_after);
}

/* The timeout path: a key that never arrives. */
static void
test_abort(const char *scratch)
{
	struct btmgr_paths	 paths;
	struct pair_state	 state;
	struct pair_report	 report;
	struct fake		 fake = { 0, 0, 1 };
	struct pair_ops		 ops = { fake_reload, fake_running, &fake };
	char			*hosts_after, *secd_after;

	printf("\nabort, for a key that never arrives\n");

	if (seed(scratch, "abort", &paths) != 0) {
		ok(0, "could not seed the sandbox");
		return;
	}

	ok(pairing_begin(&paths, &ops, speaker_address, "Soundbar X900", NULL, &state,
	    &report) == PAIR_PARKED, "a pairing is parked");

	ok(pairing_abort(&paths, &ops, &state, &report) == PAIR_DONE,
	    "abort succeeds");
	eq(report.trace, "abort,rollback", "and says what it did");

	hosts_after = slurp(paths.hosts);
	secd_after = slurp(paths.hcsecd);
	eq(hosts_after, hosts_seed, "hosts is byte-identical to before");
	eq(secd_after, secd_seed, "and so is hcsecd.conf");
	free(hosts_after);
	free(secd_after);

	ok(!state.active, "and the state is released");

	/* Completing or aborting twice must not act on a released state. */
	ok(pairing_abort(&paths, &ops, &state, &report) == PAIR_ERROR,
	    "a second abort is refused");
	ok(pairing_complete(&paths, &ops, &state, "x", NULL, 1,
	    &report) == PAIR_ERROR, "and so is completing afterwards");
}

/* An admin's edit to a config file, written in place like the daemon does. */
static int
append_text(const struct btmgr_paths *paths, const char *path, mode_t mode,
    const char *extra)
{
	char	 err[SAFEFILE_ERRLEN];
	char	*before, *after;
	int	 rc;

	before = slurp(path);
	if (before == NULL || asprintf(&after, "%s%s", before, extra) < 0) {
		free(before);
		return (-1);
	}
	rc = safefile_write(&paths->sf, path, mode, after, strlen(after), err,
	    sizeof(err)) == SAFEFILE_ERROR ? -1 : 0;
	free(before);
	free(after);

	return (rc);
}

/* A0.4: an edit made while the pairing waits survives its rollback. */
static void
test_edit_survives_abort(const char *scratch)
{
	struct btmgr_paths	 paths;
	struct pair_state	 state;
	struct pair_report	 report;
	struct fake		 fake = { 0, 0, 1 };
	struct pair_ops		 ops = { fake_reload, fake_running, &fake };
	char			*hosts_parked, *secd_parked;
	char			*hosts_after, *secd_after;

	printf("\nA0.4 an admin's edit during pairing survives the rollback\n");

	if (seed(scratch, "editabort", &paths) != 0) {
		ok(0, "could not seed the sandbox");
		return;
	}

	ok(pairing_begin(&paths, &ops, speaker_address, "Soundbar X900", "0000",
	    &state, &report) == PAIR_PARKED, "a pairing is parked");
	hosts_parked = slurp(paths.hosts);
	secd_parked = slurp(paths.hcsecd);
	ok(hosts_parked != NULL && strstr(hosts_parked, "\tSoundbar_X9\n") != NULL &&
	    secd_parked != NULL && strstr(secd_parked, "aa:bb:cc:11:22:02") != NULL,
	    "with its alias and block written");
	free(hosts_parked);
	free(secd_parked);
	ok(append_text(&paths, paths.hosts, BTMGR_MODE_HOSTS,
	    "0a:bb:cc:11:22:05    tablet\n") == 0 &&
	    append_text(&paths, paths.hcsecd, BTMGR_MODE_HCSECD,
	    "# added by the admin\n") == 0, "the admin edits both files");

	ok(pairing_abort(&paths, &ops, &state, &report) == PAIR_DONE,
	    "abort succeeds");

	hosts_after = slurp(paths.hosts);
	secd_after = slurp(paths.hcsecd);
	ok(hosts_after != NULL &&
	    strstr(hosts_after, "0a:bb:cc:11:22:05    tablet\n") != NULL,
	    "the admin's hosts line is still there");
	ok(hosts_after != NULL && strstr(hosts_after, "Soundbar_X9") == NULL,
	    "and the pairing's alias is gone");
	ok(secd_after != NULL &&
	    strstr(secd_after, "# added by the admin\n") != NULL,
	    "the admin's hcsecd.conf line is still there");
	ok(secd_after != NULL && strstr(secd_after, "aa:bb:cc:11:22:02") == NULL,
	    "and the pairing's block is gone");
	free(hosts_after);
	free(secd_after);
}

/* A0.4: a block whose marker the admin removed is theirs, so rollback keeps it. */
static void
test_marker_removed(const char *scratch)
{
	struct btmgr_paths	 paths;
	struct pair_state	 state;
	struct pair_report	 report;
	struct fake		 fake = { 0, 0, 1 };
	struct pair_ops		 ops = { fake_reload, fake_running, &fake };
	char			 err[SAFEFILE_ERRLEN];
	char			*edited, *marker, *secd_after;

	printf("\nA0.4 a block that lost its marker is not rolled back\n");

	if (seed(scratch, "markerless", &paths) != 0) {
		ok(0, "could not seed the sandbox");
		return;
	}

	ok(pairing_begin(&paths, &ops, speaker_address, "Soundbar X900", "0000",
	    &state, &report) == PAIR_PARKED, "a pairing is parked");

	/* Overwrite the marker line with a comment of the same length. */
	edited = slurp(paths.hcsecd);
	marker = edited == NULL ? NULL : strstr(edited, HCSECD_MARKER);
	if (marker != NULL)
		memset(marker + 1, 'x', strlen(HCSECD_MARKER) - 1);
	ok(marker != NULL && safefile_write(&paths.sf, paths.hcsecd,
	    BTMGR_MODE_HCSECD, edited, strlen(edited), err, sizeof(err)) !=
	    SAFEFILE_ERROR, "the admin removes our marker");
	free(edited);

	ok(pairing_abort(&paths, &ops, &state, &report) == PAIR_ERROR,
	    "abort reports the rollback as failed");
	ok(report.rolled_back == 0, "and not as rolled back");
	secd_after = slurp(paths.hcsecd);
	ok(secd_after != NULL && strstr(secd_after, "aa:bb:cc:11:22:02") != NULL,
	    "and the block stays");
	free(secd_after);
}

/* remove undoes a pairing: block, alias and store entry. */
static void
test_remove(const char *scratch)
{
	static const char	 handwritten[] =
	    "device {\n\tbdaddr\taa:bb:cc:11:22:02;\n\tname\t\"Mine\";\n"
	    "\tkey\tnokey;\n\tpin\t\"1234\";\n}\n";
	struct btmgr_paths	 paths;
	struct pair_state	 state;
	struct pair_report	 report;
	struct fake		 fake = { 0, 0, 1 };
	struct pair_ops		 ops = { fake_reload, fake_running, &fake };
	struct store		*store;
	char			 err[SAFEFILE_ERRLEN];
	char			*hosts_after, *secd_after, *secd_mine;
	char			*hosts_before, *hosts_refused, *store_before, *store_refused;
	char			*hosts_forced;

	printf("\nremove\n");

	if (seed(scratch, "remove", &paths) != 0) {
		ok(0, "could not seed the sandbox");
		return;
	}

	ok(pairing_begin(&paths, &ops, speaker_address, "Soundbar X900", "0000",
	    &state, &report) == PAIR_PARKED &&
	    pairing_complete(&paths, &ops, &state, "Soundbar X900", "speaker",
	    1000, &report) == PAIR_DONE, "a device is paired");
	fake.reloads = 0;

	ok(pairing_remove(&paths, &ops, speaker_address, 0, &report) == PAIR_DONE,
	    "remove succeeds");
	eq(report.trace, "hosts,store,secd,reload", "in that order");
	ok(fake.reloads == 1, "with one reload");
	ok(!pairing_is_paired(&paths, speaker_address), "the device is unpaired");

	hosts_after = slurp(paths.hosts);
	secd_after = slurp(paths.hcsecd);
	eq(hosts_after, hosts_seed, "hosts is back to its seed bytes");
	eq(secd_after, secd_seed, "and so is hcsecd.conf");
	free(hosts_after);
	free(secd_after);

	store = store_load(&paths);
	ok(store != NULL && !store_has(store, speaker_address),
	    "and the store entry is gone");
	store_free(store);

	/* A0.4: a block BluetoothMgr did not write is refused, and no file changes. */
	ok(pairing_begin(&paths, &ops, speaker_address, "Soundbar X900", "0000",
	    &state, &report) == PAIR_PARKED &&
	    pairing_complete(&paths, &ops, &state, "Soundbar X900", "speaker",
	    1000, &report) == PAIR_DONE, "the device is paired again");
	ok(safefile_write(&paths.sf, paths.hcsecd, BTMGR_MODE_HCSECD,
	    handwritten, strlen(handwritten), err, sizeof(err)) !=
	    SAFEFILE_ERROR, "a hand-written block is in place");
	hosts_before = slurp(paths.hosts);
	store_before = slurp(paths.store);
	ok(pairing_remove(&paths, &ops, speaker_address, 0, &report) ==
	    PAIR_REFUSED, "remove refuses it");
	secd_mine = slurp(paths.hcsecd);
	hosts_refused = slurp(paths.hosts);
	store_refused = slurp(paths.store);
	eq(secd_mine, handwritten, "and leaves hcsecd.conf as it was");
	eq(hosts_refused, hosts_before, "and hosts");
	eq(store_refused, store_before, "and the store");
	free(secd_mine);
	free(hosts_before);
	free(hosts_refused);
	free(store_before);
	free(store_refused);

	/* B4.10: with force the hand-written block goes, and hcsecd reloads. */
	fake.reloads = 0;
	ok(pairing_remove(&paths, &ops, speaker_address, 1, &report) ==
	    PAIR_DONE, "remove with force succeeds");
	ok(fake.reloads == 1, "with one reload");
	ok(!pairing_is_paired(&paths, speaker_address),
	    "and the hand-written block is gone");
	hosts_forced = slurp(paths.hosts);
	eq(hosts_forced, hosts_seed, "and hosts is back to its seed bytes");
	free(hosts_forced);
	store = store_load(&paths);
	ok(store != NULL && !store_has(store, speaker_address),
	    "and the store entry is gone");
	store_free(store);
}

/* A6.7: a paired device is refused before any file is written. */
static void
test_already_paired(const char *scratch)
{
	struct btmgr_paths	 paths;
	struct pair_state	 state;
	struct pair_report	 report;
	struct fake		 fake = { 0, 0, 1 };
	struct pair_ops		 ops = { fake_reload, fake_running, &fake };
	char			*hosts_paired, *secd_paired;
	char			*hosts_after, *secd_after;

	printf("\nA6.7 a paired device is not paired again\n");

	if (seed(scratch, "alreadypaired", &paths) != 0) {
		ok(0, "could not seed the sandbox");
		return;
	}

	ok(!pairing_is_paired(&paths, speaker_address),
	    "a new device is not paired");
	ok(pairing_begin(&paths, &ops, speaker_address, "Soundbar X900", "0000",
	    &state, &report) == PAIR_PARKED, "the first pairing parks");
	ok(pairing_complete(&paths, &ops, &state, "Soundbar X900", "speaker",
	    1000, &report) == PAIR_DONE, "and completes");
	ok(pairing_is_paired(&paths, speaker_address), "and now it is paired");
	hosts_paired = slurp(paths.hosts);
	secd_paired = slurp(paths.hcsecd);

	ok(pairing_begin(&paths, &ops, speaker_address, "Soundbar X900", "9999",
	    &state, &report) == PAIR_ALREADY_PAIRED,
	    "a second pair is refused as already paired");
	eq(report.trace, "already-paired", "and does nothing else");
	ok(!state.active, "leaving no pairing parked");

	hosts_after = slurp(paths.hosts);
	secd_after = slurp(paths.hcsecd);
	eq(hosts_after, hosts_paired, "hosts is unchanged");
	eq(secd_after, secd_paired, "and so is hcsecd.conf");
	free(hosts_paired);
	free(secd_paired);
	free(hosts_after);
	free(secd_after);
}

static void
test_store_load(const char *scratch)
{
	static const char	 bad_name[] = "{\"version\":1,\"devices\":"
	    "[{\"address\":\"aa:bb:cc:11:22:02\",\"name\":5}]}\n";
	static const uint8_t	 address[BTMGR_ADDRESS_LEN] =
	    { 0x02, 0x22, 0x11, 0xcc, 0xbb, 0xaa };
	struct btmgr_paths	 paths;
	struct store		*store;
	char			 err[SAFEFILE_ERRLEN];

	printf("\nA4 loading devices.json\n");

	if (seed(scratch, "store-load", &paths) != 0) {
		ok(0, "the sandbox could be built");
		return;
	}
	(void)unlink(paths.store);

	store = store_load(&paths);
	ok(store != NULL && store_count(store) == 0,
	    "before the first pairing the store is empty");
	store_free(store);

	if (safefile_write(&paths.sf, paths.store, BTMGR_MODE_STORE, bad_name,
	    strlen(bad_name), err, sizeof(err)) == SAFEFILE_ERROR) {
		ok(0, "devices.json could be written");
		return;
	}
	store = store_load(&paths);
	ok(store != NULL && store_has(store, address) &&
	    store_name(store, address) == NULL,
	    "a device with a bad name is kept without it");
	ok(store != NULL &&
	    store_set(store, address, "Soundbar", NULL, NULL, 0) ==
	    STORE_CHANGED &&
	    strcmp(store_name(store, address), "Soundbar") == 0,
	    "and the next update replaces it");
	store_free(store);
}

/* A later store failure must not hide that the key may not be on disk. */
static void
test_flush_warning_kept(const char *scratch)
{
	struct btmgr_paths	 paths;
	struct pair_state	 state;
	struct pair_report	 report;
	struct fake		 fake = { 0, 0, 1 };
	struct pair_ops		 ops = { fake_reload, fake_running, &fake };

	printf("\nA6 step 6 a failed key flush stays in the report\n");

	if (seed(scratch, "flush-warning", &paths) != 0) {
		ok(0, "could not seed the sandbox");
		return;
	}
	if (pairing_begin(&paths, &ops, speaker_address, "Soundbar X900", "0000",
	    &state, &report) != PAIR_PARKED) {
		ok(0, "could not park the pairing");
		return;
	}

	/* The flush reload fails, then devices.json cannot be written. */
	fake.reload_fails = 1;
	(void)mkdir(paths.store, 0700);

	ok(pairing_complete(&paths, &ops, &state, "Soundbar X900", "speaker",
	    1000, &report) == PAIR_DONE, "the pairing still completes");
	ok(strstr(report.detail, "may not be on disk") != NULL,
	    "and the detail is the flush warning, not the store failure (got \"%s\")",
	    report.detail);
}

/* A file that exists but cannot be read is not an absent file. */
static void
test_unreadable_hosts(const char *scratch)
{
	struct btmgr_paths	 paths;
	struct pair_state	 state;
	struct pair_report	 report;
	struct fake		 fake = { 0, 0, 1 };
	struct pair_ops		 ops = { fake_reload, fake_running, &fake };
	char			*text;

	printf("\nan unreadable hosts file stops the pairing\n");

	/* Root reads any file, so this only means something as a user. */
	if (geteuid() == 0)
		return;
	if (seed(scratch, "unreadable", &paths) != 0) {
		ok(0, "could not seed the sandbox");
		return;
	}

	(void)chmod(paths.hosts, 0);
	ok(pairing_begin(&paths, &ops, speaker_address, "Soundbar X900", "0000",
	    &state, &report) == PAIR_ERROR, "pairing fails");
	(void)chmod(paths.hosts, BTMGR_MODE_HOSTS);

	text = slurp(paths.hosts);
	ok(text != NULL && strcmp(text, hosts_seed) == 0, "and hosts is left as it was");
	free(text);
}

int
main(int argc, char *argv[])
{
	char	 scratch[PATH_MAX];
	int	 owned = 0;

	if (argc > 2) {
		(void)fprintf(stderr, "usage: btmgr-pairtest [directory]\n");
		return (1);
	}

	if (argc == 2)
		(void)snprintf(scratch, sizeof(scratch), "%s", argv[1]);
	else {
		char	 working[PATH_MAX];

		if (getcwd(working, sizeof(working)) == NULL) {
			(void)fprintf(stderr, "getcwd: %s\n", strerror(errno));
			return (1);
		}
		(void)snprintf(scratch, sizeof(scratch), "%s/btmgr-pairtest.XXXXXX", working);
		if (mkdtemp(scratch) == NULL) {
			(void)fprintf(stderr, "mkdtemp: %s\n", strerror(errno));
			return (1);
		}
		owned = 1;
	}

	test_order(scratch);
	test_bare_root(scratch);
	test_reload_failure(scratch);
	test_no_hcsecd(scratch);
	test_default_entry(scratch);
	test_abort(scratch);
	test_edit_survives_abort(scratch);
	test_marker_removed(scratch);
	test_already_paired(scratch);
	test_remove(scratch);
	test_store_load(scratch);
	test_flush_warning_kept(scratch);
	test_unreadable_hosts(scratch);

	printf("\n%d checks, %d failures\n", checks, failures);

	if (owned)
		rm_rf(scratch);
	else
		printf("scratch directory left at %s\n", scratch);

	if (btmgr_mc_report() != 0) {
		printf("memcheck: allocations still live\n");
		failures++;
	}

	return (failures == 0 ? 0 : 1);
}
