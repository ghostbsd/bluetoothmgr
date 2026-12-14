/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * btmgr-prototest - verification for common/proto.c. SPEC.md Part B.
 *
 * proto_parse_cmd() is the daemon's only reader of untrusted client input, and
 * it had no test of its own, so this covers the whole of it rather than only
 * the newest field.
 *
 * The PIN rules get the most attention. A PIN is the one string in the
 * protocol that must survive byte for byte: hcsecd_set() runs it through the
 * A7.1 sanitiser, which transliterates, so a PIN containing a quote would be
 * silently rewritten into a secret that no longer matches the device. These
 * checks pin down that such a PIN is refused rather than altered.
 *
 * Needs no root, no hardware and no daemon. Exits 0 when every check passes.
 */

#include <sys/cdefs.h>

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "proto.h"
#include "state.h"

/* Must come after the system headers: it redefines malloc and friends. */
#include "memcheck.h"	/* IWYU pragma: keep */

/* A valid state envelope up to "connections", so a fixture adds only its own. */
#define	STATE_HEAD \
	"{\"event\":\"state\",\"adapter_present\":true," \
	"\"powered\":true,\"discoverable\":false,\"scanning\":false," \
	"\"adapter\":{\"address\":\"1:2:3:4:5:6\",\"name\":\"a\"," \
	"\"node\":\"ubt0hci\"},"

static int	 failures;
static int	 checks;

static void	 ok(int cond, const char *fmt, ...) __printflike(2, 3);
static void	 eq(const char *got, const char *want, const char *what);
static int	 parse(const char *line, struct proto_cmd *cmd, char *code,
		     size_t codelen);
static void	 rejects(const char *line, const char *wantcode,
		     const char *what);
static void	 rejects_msg(const char *line, const char *what);
static void	 test_state_line_fits(void);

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
	ok(same, "%s%s%s%s", what, same ? "" : " (got \"", same ? "" : got,
	    same ? "" : "\")");
}

static int
parse(const char *line, struct proto_cmd *cmd, char *code, size_t codelen)
{

	code[0] = '\0';

	return (proto_parse_cmd(line, strlen(line), cmd, code, codelen));
}

static int
decode(const char *line, struct proto_msg *msg)
{
	return (proto_parse_msg(line, strlen(line), msg));
}

/* Takes ownership, so each allocation has exactly one free at one point. */
static int
decode_owned(char *line, struct proto_msg *msg)
{
	int	 rc;

	/* Zeroed first, so a failed decode still leaves a defined msg. */
	memset(msg, 0, sizeof(*msg));

	if (line == NULL)
		return (-1);

	rc = proto_parse_msg(line, strlen(line), msg);
	free(line);

	return (rc);
}

/* Takes ownership, so each allocation has exactly one free at one point. */
static void
line_has(char *line, const char *want, const char *what)
{
	if (line == NULL) {
		ok(0, "%s (the emitter returned NULL)", what);
		return;
	}

	ok(strstr(line, want) != NULL, "%s", what);
	free(line);
}

/* Assert proto_parse_msg() refuses a line outright. */
static void
rejects_msg(const char *line, const char *what)
{
	struct proto_msg	 msg;

	ok(decode(line, &msg) == -1, "%s", what);
}

/* Assert a line is refused, and refused with the code SPEC.md B6 names. */
static void
rejects(const char *line, const char *wantcode, const char *what)
{
	struct proto_cmd	 cmd;
	char			 code[32];

	if (parse(line, &cmd, code, sizeof(code)) == 0) {
		ok(0, "%s (was accepted)", what);
		return;
	}
	ok(strcmp(code, wantcode) == 0, "%s%s%s%s", what,
	    strcmp(code, wantcode) == 0 ? "" : " (code \"",
	    strcmp(code, wantcode) == 0 ? "" : code,
	    strcmp(code, wantcode) == 0 ? "" : "\")");
}

static void
test_envelope(void)
{
	struct proto_cmd	 cmd;
	char			 code[32];

	printf("\nB3 the envelope\n");

	ok(parse("{\"id\":1,\"cmd\":\"get_state\"}", &cmd, code,
	    sizeof(code)) == 0, "a minimal command parses");
	ok(cmd.id == 1, "the id is read");
	eq(cmd.name, "get_state", "and the command name");
	ok(!cmd.has_address && !cmd.has_pin && !cmd.has_on && !cmd.has_timeout,
	    "with every optional field absent");

	rejects("", "bad_json", "an empty line is bad_json");
	rejects("not json", "bad_json", "rubbish is bad_json");
	rejects("[1,2,3]", "bad_json", "a JSON array is not an envelope");
	rejects("\"a string\"", "bad_json", "nor is a bare string");
	rejects("{\"cmd\":\"get_state\"}", "missing_id", "no id is missing_id");
	rejects("{\"id\":\"1\",\"cmd\":\"get_state\"}", "missing_id",
	    "a string id is missing_id, not coerced");
	rejects("{\"id\":-1,\"cmd\":\"get_state\"}", "missing_id",
	    "a negative id is refused");
	rejects("{\"id\":4294967297,\"cmd\":\"get_state\"}", "missing_id",
	    "an id past INT_MAX is refused, not narrowed to 1");
	rejects("{\"id\":1}", "missing_cmd", "no cmd is missing_cmd");
	rejects("{\"id\":1,\"cmd\":42}", "missing_cmd", "a non-string cmd too");

	/*
	 * B3.1 wants the error addressed to the request that caused it, so the
	 * id has to survive a failure further down the message.
	 */
	ok(parse("{\"id\":77,\"cmd\":\"connect\",\"address\":42}", &cmd, code,
	    sizeof(code)) == -1 && cmd.id == 77,
	    "a later failure still recovers the id, per B3.1");

	/* A command name longer than the buffer must not be truncated in. */
	rejects("{\"id\":1,\"cmd\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\"}",
	    "not_found", "an over-long command name is refused");
}

static void
test_address(void)
{
	struct proto_cmd	 cmd;
	char			 code[32];

	printf("\naddress\n");

	ok(parse("{\"id\":2,\"cmd\":\"connect\",\"address\":\"aa:bb:cc:11:22:02\"}",
	    &cmd, code, sizeof(code)) == 0, "an address parses");
	ok(cmd.has_address, "and is marked present");

	/* bt_aton is the lenient dialect, so one digit per octet is valid. */
	ok(parse("{\"id\":2,\"cmd\":\"connect\",\"address\":\"1:2:3:4:5:6\"}",
	    &cmd, code, sizeof(code)) == 0 && cmd.has_address,
	    "a short-form address parses, as bt_aton accepts it");

	rejects("{\"id\":2,\"cmd\":\"connect\",\"address\":42}", "bad_address",
	    "a non-string address is bad_address");
	rejects("{\"id\":2,\"cmd\":\"connect\",\"address\":\"nonsense\"}",
	    "bad_address", "an unparseable address is bad_address");
	rejects("{\"id\":2,\"cmd\":\"connect\",\"address\":\"\"}", "bad_address",
	    "an empty address is bad_address");
	rejects("{\"id\":2,\"cmd\":\"connect\",\"address\":null}", "bad_address",
	    "an explicit null address is an error, not an omission");
}

static void
test_scalars(void)
{
	struct proto_cmd	 cmd;
	char			 code[32];

	printf("\ntimeout and on\n");

	ok(parse("{\"id\":3,\"cmd\":\"set_discoverable\",\"timeout\":60}",
	    &cmd, code, sizeof(code)) == 0 && cmd.has_timeout &&
	    cmd.timeout == 60, "a timeout parses");
	ok(parse("{\"id\":3,\"cmd\":\"set_discoverable\",\"on\":true}",
	    &cmd, code, sizeof(code)) == 0 && cmd.has_on && cmd.on == 1,
	    "on true parses");
	ok(parse("{\"id\":3,\"cmd\":\"set_discoverable\",\"on\":false}",
	    &cmd, code, sizeof(code)) == 0 && cmd.has_on && cmd.on == 0,
	    "on false parses and is distinguishable from absent");

	rejects("{\"id\":3,\"cmd\":\"set_discoverable\",\"timeout\":\"60\"}",
	    "bad_json", "a string timeout is not coerced");
	rejects("{\"id\":3,\"cmd\":\"set_discoverable\",\"timeout\":1.5}",
	    "bad_json", "nor is a fractional one");
	rejects("{\"id\":3,\"cmd\":\"set_discoverable\","
	    "\"timeout\":4294967296}", "bad_json",
	    "a timeout past INT_MAX is refused, not narrowed to 0");
	rejects("{\"id\":3,\"cmd\":\"set_discoverable\",\"on\":1}",
	    "bad_json", "on must be a boolean, not 1");

	/* B4.10 */
	ok(parse("{\"id\":3,\"cmd\":\"remove\",\"force\":true}",
	    &cmd, code, sizeof(code)) == 0 && cmd.has_force && cmd.force == 1,
	    "force true parses");
	ok(parse("{\"id\":3,\"cmd\":\"remove\",\"force\":false}",
	    &cmd, code, sizeof(code)) == 0 && cmd.has_force && cmd.force == 0,
	    "force false parses");
	ok(parse("{\"id\":3,\"cmd\":\"remove\"}",
	    &cmd, code, sizeof(code)) == 0 && !cmd.has_force,
	    "a request without force has none");
	rejects("{\"id\":3,\"cmd\":\"remove\",\"force\":1}",
	    "bad_json", "force must be a boolean, not 1");

	/*
	 * The range check lives in the handler, not here, because the limit is
	 * about Write_Scan_Enable rather than about the wire format. Parsing a
	 * huge value must therefore still succeed.
	 */
	ok(parse("{\"id\":3,\"cmd\":\"set_discoverable\",\"timeout\":999999}",
	    &cmd, code, sizeof(code)) == 0,
	    "an out-of-range timeout parses; the handler range checks it");
}

static void
test_scan(void)
{
	struct proto_cmd	 cmd;
	char			 code[32];

	printf("\nB4 scan\n");

	ok(parse("{\"id\":4,\"cmd\":\"scan\",\"action\":\"start\"}", &cmd,
	    code, sizeof(code)) == 0 && cmd.has_action &&
	    cmd.action == PROTO_ACTION_START, "action start parses");
	ok(!cmd.has_duration, "with duration absent");
	ok(parse("{\"id\":4,\"cmd\":\"scan\",\"action\":\"stop\"}", &cmd,
	    code, sizeof(code)) == 0 && cmd.has_action &&
	    cmd.action == PROTO_ACTION_STOP, "action stop parses");
	ok(parse("{\"id\":4,\"cmd\":\"scan\"}", &cmd, code,
	    sizeof(code)) == 0 && !cmd.has_action,
	    "an absent action is absent, for the handler to refuse");

	rejects("{\"id\":4,\"cmd\":\"scan\",\"action\":\"pause\"}", "bad_json",
	    "an unknown action is bad_json");
	rejects("{\"id\":4,\"cmd\":\"scan\",\"action\":1}", "bad_json",
	    "a non-string action is bad_json");
	rejects("{\"id\":4,\"cmd\":\"scan\",\"action\":null}", "bad_json",
	    "an explicit null action is an error, not an omission");

	ok(parse("{\"id\":4,\"cmd\":\"scan\",\"action\":\"start\","
	    "\"duration\":20}", &cmd, code, sizeof(code)) == 0 &&
	    cmd.has_duration && cmd.duration == 20, "a duration parses");
	rejects("{\"id\":4,\"cmd\":\"scan\",\"duration\":\"20\"}", "bad_json",
	    "a string duration is not coerced");
	rejects("{\"id\":4,\"cmd\":\"scan\",\"duration\":2.5}", "bad_json",
	    "nor is a fractional one");
	rejects("{\"id\":4,\"cmd\":\"scan\",\"duration\":4294967306}",
	    "bad_json",
	    "a duration past INT_MAX is refused, not narrowed to 10");
	ok(parse("{\"id\":4,\"cmd\":\"scan\",\"duration\":999}", &cmd, code,
	    sizeof(code)) == 0,
	    "an out-of-range duration parses; the handler range checks it");
}

/* B4 pair. The PIN is a secret, so it is never transliterated. */
static void
test_pin(void)
{
	struct proto_cmd	 cmd;
	char			 code[32];
	char			 line[128];
	size_t			 i;
	static const struct {
		const char	*pin;
		const char	*what;
	} bad[] = {
		{ "",		"an empty PIN" },
		{ "12345678901234567", "a 17 byte PIN, one over NG_HCI_PIN_SIZE" },
		{ "12\\\\34",	"a PIN containing a backslash" },
		{ "12\\u000134",	"a PIN containing a control character" },
		{ "12\\u007f34",	"a PIN containing DEL" },
	};

	printf("\nB4 the pair PIN\n");

	ok(parse("{\"id\":4,\"cmd\":\"pair\",\"address\":\"1:2:3:4:5:6\","
	    "\"pin\":\"0000\"}", &cmd, code, sizeof(code)) == 0,
	    "the ordinary numeric PIN parses");
	ok(cmd.has_pin, "and is marked present");
	eq(cmd.pin, "0000", "and is carried byte for byte");

	/* Absent is how "this device needs no PIN" is spelled. */
	ok(parse("{\"id\":4,\"cmd\":\"pair\",\"address\":\"1:2:3:4:5:6\"}",
	    &cmd, code, sizeof(code)) == 0 && !cmd.has_pin,
	    "an absent PIN parses and is distinguishable from any value");

	/* Exactly at the limit must be accepted, since 16 is legal. */
	ok(parse("{\"id\":4,\"cmd\":\"pair\",\"pin\":\"1234567890123456\"}",
	    &cmd, code, sizeof(code)) == 0 && cmd.has_pin,
	    "a 16 byte PIN is accepted, the limit being inclusive");
	eq(cmd.pin, "1234567890123456", "and kept whole");

	/* Letters are unusual but legal, and must not be mangled. */
	ok(parse("{\"id\":4,\"cmd\":\"pair\",\"pin\":\"ab-CD_ef\"}",
	    &cmd, code, sizeof(code)) == 0, "a non-numeric PIN is accepted");
	eq(cmd.pin, "ab-CD_ef", "unchanged");

	rejects("{\"id\":4,\"cmd\":\"pair\",\"pin\":42}", "bad_json",
	    "a non-string PIN is bad_json");

	for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		char	 what[96];

		(void)snprintf(line, sizeof(line),
		    "{\"id\":4,\"cmd\":\"pair\",\"pin\":\"%s\"}", bad[i].pin);
		(void)snprintf(what, sizeof(what), "%s is refused",
		    bad[i].what);
		rejects(line, "bad_json", what);
	}

	/*
	 * The quote case needs its own line, since embedding it in the format
	 * above would end the JSON string early and test the parser instead.
	 */
	rejects("{\"id\":4,\"cmd\":\"pair\",\"pin\":\"12\\\"34\"}", "bad_json",
	    "a PIN containing a double quote is refused, not transliterated");
}

/* B4 pair's name. Unlike the PIN this is cosmetic, so A7.1 may rewrite it. */
static void
test_name(void)
{
	struct proto_cmd	 cmd;
	char			 code[32];
	char			 line[BTMGR_NAME_SIZE + 64];
	char			 toolong[BTMGR_NAME_SIZE + 8];

	printf("\nB4 the pair name\n");

	ok(parse("{\"id\":5,\"cmd\":\"pair\",\"name\":\"Soundbar X900\"}", &cmd,
	    code, sizeof(code)) == 0, "a name parses");
	ok(cmd.has_device_name, "and is marked present");
	eq(cmd.device_name, "Soundbar X900", "and is carried through");

	ok(parse("{\"id\":5,\"cmd\":\"pair\"}", &cmd, code, sizeof(code)) == 0 &&
	    !cmd.has_device_name, "an absent name is distinguishable from any value");

	/* A quote or a control character is the sanitiser's problem, not ours. */
	ok(parse("{\"id\":5,\"cmd\":\"pair\",\"name\":\"a \\\" quote\"}", &cmd,
	    code, sizeof(code)) == 0, "a name containing a quote is accepted");
	eq(cmd.device_name, "a \" quote",
	    "unchanged, for A7.1 to transliterate later");

	rejects("{\"id\":5,\"cmd\":\"pair\",\"name\":42}", "bad_json",
	    "a non-string name is bad_json");
	rejects("{\"id\":5,\"cmd\":\"pair\",\"name\":\"\"}", "bad_json",
	    "an empty name is refused, keeping one spelling for absent");
	rejects("{\"id\":5,\"cmd\":\"pair\",\"name\":\"a\\u0001b\"}",
	    "bad_json", "a name with a control character is refused");
	rejects("{\"id\":5,\"cmd\":\"pair\",\"name\":\"a\\u007fb\"}",
	    "bad_json", "and so is one with DEL");

	memset(toolong, 'a', sizeof(toolong) - 1);
	toolong[sizeof(toolong) - 1] = '\0';
	(void)snprintf(line, sizeof(line),
	    "{\"id\":5,\"cmd\":\"pair\",\"name\":\"%s\"}", toolong);
	rejects(line, "bad_json", "a name over BTMGR_NAME_SIZE is refused");
}

/*
 * The encoder is the parser's inverse, so encoding then parsing must give back
 * what went in. That is the only check that actually enforces proto.h's claim
 * that the two cannot disagree.
 */
static void
round_trip(const struct proto_cmd *sent, const char *what)
{
	struct proto_cmd	 got;
	char			*line;
	char			 code[32];
	int			 same;

	line = proto_encode_cmd(sent);
	if (line == NULL) {
		ok(0, "%s (encode returned NULL)", what);
		return;
	}

	if (proto_parse_cmd(line, strlen(line), &got, code, sizeof(code)) != 0) {
		ok(0, "%s (its own output failed to parse: %s)", what, code);
		goto done;
	}

	same = got.id == sent->id &&
	    strcmp(got.name, sent->name) == 0 &&
	    got.has_address == sent->has_address &&
	    got.has_timeout == sent->has_timeout &&
	    got.timeout == sent->timeout &&
	    got.has_on == sent->has_on &&
	    got.on == sent->on &&
	    got.has_force == sent->has_force &&
	    got.force == sent->force &&
	    got.has_pin == sent->has_pin &&
	    got.has_device_name == sent->has_device_name &&
	    got.has_action == sent->has_action &&
	    got.action == sent->action &&
	    got.has_duration == sent->has_duration &&
	    got.duration == sent->duration &&
	    (!sent->has_address ||
	    memcmp(&got.address, &sent->address, sizeof(got.address)) == 0) &&
	    (!sent->has_pin || strcmp(got.pin, sent->pin) == 0) &&
	    (!sent->has_device_name ||
	    strcmp(got.device_name, sent->device_name) == 0);

	ok(same, "%s%s%s", what, same ? "" : " via ", same ? "" : line);

done:
	free(line);
}

static void
test_encode(void)
{
	struct proto_cmd	 cmd;
	char			*line;

	printf("\nencoding commands\n");

	/* The shape of every line: one object, newline terminated, per B1.2. */
	memset(&cmd, 0, sizeof(cmd));
	cmd.id = 1;
	(void)strlcpy(cmd.name, "get_state", sizeof(cmd.name));
	line = proto_encode_cmd(&cmd);
	ok(line != NULL, "a bare command encodes");
	if (line != NULL) {
		eq(line, "{\"id\":1,\"cmd\":\"get_state\"}\n",
		    "with no absent field emitted");
		free(line);
	}

	/* Refusals, so a malformed struct cannot reach the daemon. */
	ok(proto_encode_cmd(NULL) == NULL, "a NULL command is refused");

	memset(&cmd, 0, sizeof(cmd));
	cmd.id = -1;
	(void)strlcpy(cmd.name, "get_state", sizeof(cmd.name));
	ok(proto_encode_cmd(&cmd) == NULL, "a negative id is refused, per B3.1");

	memset(&cmd, 0, sizeof(cmd));
	cmd.id = 2;
	ok(proto_encode_cmd(&cmd) == NULL, "an empty command name is refused");

	printf("\nencode then parse\n");

	memset(&cmd, 0, sizeof(cmd));
	cmd.id = 3;
	(void)strlcpy(cmd.name, "get_state", sizeof(cmd.name));
	round_trip(&cmd, "get_state survives a round trip");

	memset(&cmd, 0, sizeof(cmd));
	cmd.id = 4;
	(void)strlcpy(cmd.name, "connect", sizeof(cmd.name));
	cmd.has_address = 1;
	(void)bt_aton("aa:bb:cc:11:22:02", &cmd.address);
	round_trip(&cmd, "connect with an address");

	memset(&cmd, 0, sizeof(cmd));
	cmd.id = 6;
	(void)strlcpy(cmd.name, "remove", sizeof(cmd.name));
	cmd.has_address = 1;
	(void)bt_aton("aa:bb:cc:11:22:02", &cmd.address);
	cmd.has_force = 1;
	cmd.force = 1;
	round_trip(&cmd, "remove with force");

	memset(&cmd, 0, sizeof(cmd));
	cmd.id = 5;
	(void)strlcpy(cmd.name, "pair", sizeof(cmd.name));
	cmd.has_address = 1;
	(void)bt_aton("aa:bb:cc:11:22:02", &cmd.address);
	cmd.has_pin = 1;
	(void)strlcpy(cmd.pin, "0000", sizeof(cmd.pin));
	cmd.has_device_name = 1;
	(void)strlcpy(cmd.device_name, "Soundbar X900",
	    sizeof(cmd.device_name));
	round_trip(&cmd, "pair with address, pin and name");

	/* on = false must survive, not be mistaken for absent. */
	memset(&cmd, 0, sizeof(cmd));
	cmd.id = 6;
	(void)strlcpy(cmd.name, "set_discoverable", sizeof(cmd.name));
	cmd.has_on = 1;
	cmd.on = 0;
	round_trip(&cmd, "set_discoverable with on false, not absent");

	memset(&cmd, 0, sizeof(cmd));
	cmd.id = 7;
	(void)strlcpy(cmd.name, "set_discoverable", sizeof(cmd.name));
	cmd.has_timeout = 1;
	cmd.timeout = 0;
	round_trip(&cmd, "set_discoverable with timeout zero, not absent");

	/*
	 * The encoder refuses every PIN the parser refuses, so a frontend
	 * finds out before the round trip rather than after it.
	 */
	memset(&cmd, 0, sizeof(cmd));
	cmd.id = 8;
	(void)strlcpy(cmd.name, "pair", sizeof(cmd.name));
	cmd.has_pin = 1;
	(void)strlcpy(cmd.pin, "12\"34", sizeof(cmd.pin));
	ok(proto_encode_cmd(&cmd) == NULL, "a PIN with a quote is not encodable");

	cmd.pin[0] = '\0';
	ok(proto_encode_cmd(&cmd) == NULL, "nor is an empty one");

	/*
	 * A device name is arbitrary bytes from the device, so it can be
	 * invalid UTF-8. jansson refuses it, and an unchecked insertion used
	 * to render the command with the name silently missing.
	 */
	memset(&cmd, 0, sizeof(cmd));
	cmd.id = 11;
	(void)strlcpy(cmd.name, "pair", sizeof(cmd.name));
	cmd.has_device_name = 1;
	cmd.device_name[0] = 'Z';
	cmd.device_name[1] = (char)0xff;
	cmd.device_name[2] = '\0';
	ok(proto_encode_cmd(&cmd) == NULL,
	    "a name with invalid UTF-8 fails rather than dropping the field");

	/* Same asymmetry for the name: the parser refuses empty, so do we. */
	memset(&cmd, 0, sizeof(cmd));
	cmd.id = 10;
	(void)strlcpy(cmd.name, "pair", sizeof(cmd.name));
	cmd.has_device_name = 1;
	ok(proto_encode_cmd(&cmd) == NULL,
	    "an empty device name is not encodable either");

	/*
	 * An over-long PIN is unrepresentable here: cmd.pin is
	 * BTMGR_PIN_MAX + 1 bytes, so one cannot be built to encode. The
	 * parser covers that case, where the string arrives from the wire.
	 */

	/* A name with a quote is legal and must survive JSON escaping. */
	memset(&cmd, 0, sizeof(cmd));
	cmd.id = 9;
	(void)strlcpy(cmd.name, "pair", sizeof(cmd.name));
	cmd.has_device_name = 1;
	(void)strlcpy(cmd.device_name, "a \" quote", sizeof(cmd.device_name));
	round_trip(&cmd, "a device name containing a quote survives escaping");

	memset(&cmd, 0, sizeof(cmd));
	cmd.id = 12;
	(void)strlcpy(cmd.name, "scan", sizeof(cmd.name));
	cmd.has_action = 1;
	cmd.action = PROTO_ACTION_START;
	cmd.has_duration = 1;
	cmd.duration = 20;
	round_trip(&cmd, "scan start with a duration");

	memset(&cmd, 0, sizeof(cmd));
	cmd.id = 13;
	(void)strlcpy(cmd.name, "scan", sizeof(cmd.name));
	cmd.has_action = 1;
	cmd.action = PROTO_ACTION_STOP;
	round_trip(&cmd, "scan stop");

	memset(&cmd, 0, sizeof(cmd));
	cmd.id = 14;
	(void)strlcpy(cmd.name, "scan", sizeof(cmd.name));
	cmd.has_duration = 1;
	cmd.duration = 0;
	round_trip(&cmd, "duration zero, not absent");

	memset(&cmd, 0, sizeof(cmd));
	cmd.id = 15;
	(void)strlcpy(cmd.name, "scan", sizeof(cmd.name));
	cmd.has_action = 1;
	ok(proto_encode_cmd(&cmd) == NULL,
	    "an action that is neither start nor stop is not encodable");
}

/*
 * Decoding. The strongest cases feed proto_parse_msg() the daemon's own
 * emitters rather than hand-written JSON, so the two cannot drift apart.
 */
static void
test_decode(void)
{
	struct proto_msg	 msg;
	struct state		 st;
	char			 want[BTMGR_NAME_SIZE + 16];
	size_t			 prefix;

	printf("\nB3.3 decoding replies and events\n");

	/* Straight from proto_ok(), which is what the daemon really sends. */
	ok(decode_owned(proto_ok(7), &msg) == 0,
	    "the daemon's own ok reply decodes");
	ok(msg.kind == PROTO_MSG_REPLY, "as a reply");
	ok(msg.request_id == 7, "with the id it was addressed to");
	ok(msg.succeeded == 1, "and succeeded set");

	ok(decode_owned(proto_error(8, "busy", "a pairing is in progress"),
	    &msg) == 0, "the daemon's own error reply decodes");
	ok(msg.kind == PROTO_MSG_REPLY, "also as a reply");
	ok(msg.request_id == 8, "with its id");
	ok(msg.succeeded == 0, "and succeeded clear");
	eq(msg.error_code, "busy", "carrying the B6 code");
	eq(msg.error_detail, "a pairing is in progress", "and the detail");

	/* B2.1 needs the proto number, so hello must expose it. */
	ok(decode_owned(proto_hello(), &msg) == 0, "hello decodes");
	ok(msg.kind == PROTO_MSG_EVENT, "as an event");
	eq(msg.event_name, "hello", "named hello");
	ok(msg.has_proto_version && msg.proto_version == BTMGR_PROTO_VERSION,
	    "exposing the proto version B2.1 makes the client check");
	ok(decode("{\"event\":\"hello\",\"proto\":4294967296}", &msg) == 0 &&
	    !msg.has_proto_version,
	    "a proto past INT_MAX is no version, so it cannot wrap to 0");

	printf("\nthe state event\n");

	memset(&st, 0, sizeof(st));
	st.adapter_present = 1;
	st.powered = 1;
	st.discoverable = 0;
	st.scanning = 1;
	st.nconns = 0;

	ok(decode_owned(proto_state_event(&st), &msg) == 0,
	    "a state event decodes");
	ok(msg.has_state, "and is marked as carrying state");
	ok(msg.state.adapter_present == 1, "adapter_present survives");
	ok(msg.state.powered == 1, "powered survives");
	ok(msg.state.discoverable == 0,
	    "discoverable false survives, not defaulted true");
	ok(msg.state.scanning == 1, "scanning survives");
	ok(msg.state.connection_count == 0, "an empty connection list counts 0");

	/* One connection is what flips the applet to its connected icon. */
	st.nconns = 1;
	st.conns[0].handle = 72;
	st.conns[0].acl = 1;
	ok(decode_owned(proto_state_event(&st), &msg) == 0,
	    "a state event with a connection decodes");
	ok(msg.state.connection_count == 1, "and counts it");

	/*
	 * Round trip every connection field through the daemon's own emitter,
	 * so the two halves cannot drift. The applet's device list is built
	 * from exactly these.
	 */
	printf("\nB5 decoding the connections array\n");

	memset(&st, 0, sizeof(st));
	st.adapter_present = 1;
	st.nconns = 2;
	(void)bt_aton("aa:bb:cc:11:22:01", &st.conns[0].bdaddr);
	st.conns[0].handle = 72;
	st.conns[0].acl = 1;
	st.conns[0].encrypted = 1;
	st.conns[0].master = 1;
	(void)bt_aton("aa:bb:cc:11:22:02", &st.conns[1].bdaddr);
	st.conns[1].handle = 65535;
	st.conns[1].acl = 0;
	st.conns[1].encrypted = 0;
	st.conns[1].master = 0;

	ok(decode_owned(proto_state_event(&st), &msg) == 0,
	    "two connections decode");
	ok(msg.state.connection_count == 2, "both are counted");
	ok(bdaddr_same(&msg.state.connections[0].address, &st.conns[0].bdaddr),
	    "the first address survives");
	ok(bdaddr_same(&msg.state.connections[1].address, &st.conns[1].bdaddr),
	    "so does the second, in order");
	ok(msg.state.connections[0].handle == 72, "the handle survives");
	ok(msg.state.connections[1].handle == 65535,
	    "including the largest a uint16 holds");
	ok(msg.state.connections[0].acl == 1, "an ACL link decodes as acl");
	ok(msg.state.connections[1].acl == 0, "and a SCO link as sco");
	ok(msg.state.connections[0].encrypted == 1, "encrypted true survives");
	ok(msg.state.connections[1].encrypted == 0,
	    "encrypted false survives, not defaulted");
	ok(msg.state.connections[0].master == 1, "the master role survives");
	ok(msg.state.connections[1].master == 0, "and the slave role");

	/* The adapter object, which the popup needs to name what it is on. */
	(void)bt_aton("aa:bb:cc:11:22:03", &st.adapter.bdaddr);
	(void)strlcpy(st.adapter.name, "a pc", sizeof(st.adapter.name));
	(void)strlcpy(st.adapter.node, "ubt0hci", sizeof(st.adapter.node));

	ok(decode_owned(proto_state_event(&st), &msg) == 0,
	    "a state event with an adapter decodes");
	ok(bdaddr_same(&msg.state.address, &st.adapter.bdaddr),
	    "the adapter address survives");
	eq(msg.state.name, "a pc", "so does its name");
	eq(msg.state.node, "ubt0hci", "and its netgraph node");

	/* A7 and B1.4 replace bad bytes, so the decoder must accept what they emit. */
	st.adapter.name[0] = 'u';
	st.adapter.name[1] = (char)0xff;
	st.adapter.name[2] = '\0';
	ok(decode_owned(proto_state_event(&st), &msg) == 0,
	    "an adapter whose name needed replacing still decodes");
	eq(msg.state.name, "u?", "with the replacement the emitter made");

	/*
	 * More connections than the array holds. Without the clamp this writes
	 * past connections[], so this checks the overrun as much as the count.
	 */
	{
		char	 line[8192];
		size_t	 used;
		int	 i, extra;

		extra = BTMGR_MAX_CONNS + 8;
		used = (size_t)snprintf(line, sizeof(line),
		    STATE_HEAD "\"devices\":[],\"connections\":[");

		for (i = 0; i < extra && used < sizeof(line) / 2; i++)
			used += (size_t)snprintf(line + used,
			    sizeof(line) - used,
			    "%s{\"address\":\"1:2:3:4:5:%x\",\"handle\":%d,"
			    "\"link\":\"acl\",\"encrypted\":false,"
			    "\"role\":\"master\"}", i == 0 ? "" : ",",
			    i & 0xf, i);

		(void)snprintf(line + used, sizeof(line) - used, "]}");

		ok(i == extra, "the oversized line was built in full");
		ok(decode(line, &msg) == 0,
		    "a state event with more connections than the cap decodes");
		ok(msg.state.connection_count == BTMGR_MAX_CONNS,
		    "and stops at BTMGR_MAX_CONNS instead of overrunning");
	}

	/* A connection missing any field would be shown as something invented. */
	rejects_msg(STATE_HEAD "\"connections\":[{}],\"devices\":[]}",
	    "a connection with no fields is refused");
	rejects_msg(STATE_HEAD "\"connections\":[{\"address\":\"nonsense\","
	    "\"handle\":1,\"link\":\"acl\",\"encrypted\":false,"
	    "\"role\":\"master\"}],\"devices\":[]}",
	    "an unparseable connection address is refused");
	rejects_msg(STATE_HEAD "\"connections\":[{\"address\":\"1:2:3:4:5:6\","
	    "\"handle\":1,\"link\":\"usb\",\"encrypted\":false,"
	    "\"role\":\"master\"}],\"devices\":[]}",
	    "a link type that is neither acl nor sco is refused");
	rejects_msg(STATE_HEAD "\"connections\":[{\"address\":\"1:2:3:4:5:6\","
	    "\"handle\":1,\"link\":\"acl\",\"encrypted\":false,"
	    "\"role\":\"peer\"}],\"devices\":[]}",
	    "a role that is neither master nor slave is refused");
	rejects_msg(STATE_HEAD "\"connections\":[{\"address\":\"1:2:3:4:5:6\","
	    "\"handle\":65536,\"link\":\"acl\",\"encrypted\":false,"
	    "\"role\":\"master\"}],\"devices\":[]}",
	    "a handle wider than a uint16 is refused, not narrowed");
	rejects_msg(STATE_HEAD "\"connections\":[\"not an object\"],"
	    "\"devices\":[]}",
	    "a connections entry that is not an object is refused");

	/* The adapter object is required while adapter_present. */
	rejects_msg("{\"event\":\"state\",\"adapter_present\":true,"
	    "\"powered\":true,\"discoverable\":false,\"scanning\":false,"
	    "\"connections\":[],\"devices\":[]}",
	    "a present adapter with no adapter object is refused");
	rejects_msg(STATE_HEAD "\"connections\":[],\"devices\":[],"
	    "\"adapter\":{\"address\":\"nonsense\",\"name\":\"a\","
	    "\"node\":\"ubt0hci\"}}",
	    "an unparseable adapter address is refused");

	/*
	 * The adapter name comes from HCI_Read_Local_Name, so it can be invalid
	 * UTF-8. B1.4 requires the bad bytes to be replaced. Returning NULL
	 * instead, as this used to, stops every client's state updates with no
	 * error reported anywhere.
	 */
	st.adapter_present = 1;
	st.adapter.name[0] = 'u';
	st.adapter.name[1] = (char)0xff;
	st.adapter.name[2] = '\0';
	line_has(proto_state_event(&st), "\"name\":\"u?\"",
	    "a non-UTF-8 adapter name is replaced, not fatal, per B1.4");

	/* The longest name a controller can report, every byte of it invalid. */
	memset(st.adapter.name, 0xff, sizeof(st.adapter.name) - 1);
	st.adapter.name[sizeof(st.adapter.name) - 1] = '\0';

	/*
	 * Build the whole field, closing quote included. A prefix of question
	 * marks would also match an emitter that replaced the first few bytes
	 * and dropped the rest, so only the exact count proves the length.
	 */
	(void)strlcpy(want, "\"name\":\"", sizeof(want));
	prefix = strlen(want);
	memset(want + prefix, '?', BTMGR_NAME_SIZE - 1);
	want[prefix + BTMGR_NAME_SIZE - 1] = '"';
	want[prefix + BTMGR_NAME_SIZE] = '\0';

	line_has(proto_state_event(&st), want,
	    "all 248 invalid bytes are replaced, none dropped");

	/*
	 * A valid multibyte name must survive untouched, as the raw bytes:
	 * B1.4 says the wire is UTF-8, and we pass no JSON_ENSURE_ASCII.
	 */
	(void)strlcpy(st.adapter.name, "caf\xc3\xa9", sizeof(st.adapter.name));
	line_has(proto_state_event(&st), "\"name\":\"caf\xc3\xa9\"",
	    "a valid UTF-8 name reaches the wire unescaped");

	printf("\nmalformed and unknown\n");

	ok(decode("", &msg) == -1, "an empty line is refused");
	ok(decode("not json", &msg) == -1, "rubbish is refused");
	ok(decode("[1,2]", &msg) == -1, "an array is not a message");
	ok(decode("{\"ok\":true}", &msg) == -1,
	    "an object with neither id nor event is refused, per B3.3");

	/* A reply without ok is not a reply. */
	ok(decode("{\"id\":1}", &msg) == -1, "a reply with no ok is refused");

	/*
	 * An incomplete state event must be refused, not reported as an
	 * adapter that is absent, which is what the applet hides itself for.
	 */
	ok(decode("{\"event\":\"state\",\"powered\":true,\"discoverable\":false,"
	    "\"scanning\":false,\"connections\":[]}",
	    &msg) == -1, "a state event missing adapter_present is refused");
	ok(decode("{\"event\":\"state\",\"adapter_present\":true,"
	    "\"powered\":true,\"discoverable\":false,\"scanning\":false}",
	    &msg) == -1, "a state event with no connections array is refused");
	ok(decode("{\"event\":\"state\",\"adapter_present\":\"yes\","
	    "\"powered\":true,\"discoverable\":false,\"scanning\":false,"
	    "\"connections\":[]}", &msg) == -1,
	    "a state event with a non-boolean flag is refused");

	/* An id that narrows to a pending one must not complete it. */
	ok(decode("{\"id\":4294967296,\"ok\":true}", &msg) == -1,
	    "an id past INT_MAX is refused, not truncated");
	ok(decode("{\"id\":-5,\"ok\":true}", &msg) == -1,
	    "a negative id is refused");
	ok(decode("{\"id\":2147483647,\"ok\":true}", &msg) == 0 &&
	    msg.request_id == 2147483647, "INT_MAX itself is still accepted");

	/* B3.3 makes reply and event exclusive, so both at once is malformed. */
	ok(decode("{\"id\":3,\"event\":\"state\",\"ok\":true}", &msg) == -1,
	    "a message carrying both id and event is refused");

	/* B7 will grow. An unknown event must decode, not fail. */
	ok(decode("{\"event\":\"pairing_progress\",\"stage\":3}",
	    &msg) == 0, "an event this build does not know still decodes");
	ok(msg.kind == PROTO_MSG_EVENT, "as an event");
	eq(msg.event_name, "pairing_progress", "with its name available");
	ok(msg.has_state == 0, "and no state claimed");
}

static void
test_device_found(void)
{
	const uint8_t		 device_class[NG_HCI_CLASS_SIZE] =
	    { 0x3c, 0x04, 0x28 };
	struct proto_msg	 msg;
	bdaddr_t		 address;
	char			*line;

	printf("\nB7 device_found\n");

	(void)bt_aton("aa:bb:cc:11:22:03", &address);

	line = proto_device_found_event(&address, device_class, "av", NULL);
	ok(line != NULL, "a device_found event encodes");
	if (line == NULL)
		return;

	eq(line, "{\"event\":\"device_found\",\"address\":\"aa:bb:cc:11:22:03\","
	    "\"class\":\"28:04:3c\",\"type\":\"av\"}\n",
	    "with the class printed high byte first");

	ok(decode_owned(line, &msg) == 0 && msg.kind == PROTO_MSG_EVENT,
	    "and decodes as an event");
	eq(msg.event_name, "device_found", "named device_found");
	ok(msg.has_found_device, "with the device decoded");
	ok(memcmp(&msg.found_device.address, &address, sizeof(address)) == 0,
	    "its address survives");
	ok(memcmp(msg.found_device.device_class, device_class,
	    sizeof(device_class)) == 0,
	    "its class comes back low byte first, as it went in");
	eq(msg.found_device.type, "av", "and its type");
	eq(msg.found_device.name, "", "and no name before B7.3 resolves one");

	line = proto_device_found_event(&address, device_class, "av", "Speaker");
	ok(line != NULL && strstr(line, ",\"name\":\"Speaker\"}") != NULL,
	    "a resolved name is carried");
	ok(line != NULL && decode_owned(line, &msg) == 0, "and decodes");
	eq(msg.found_device.name, "Speaker", "with the name intact");
	rejects_msg("{\"event\":\"device_found\","
	    "\"address\":\"aa:bb:cc:11:22:03\","
	    "\"class\":\"28:04:3c\",\"type\":\"av\",\"name\":42}",
	    "a name that is not a string is refused");

	rejects_msg("{\"event\":\"device_found\",\"class\":\"28:04:3c\","
	    "\"type\":\"av\"}", "a device_found without address is refused");
	rejects_msg("{\"event\":\"device_found\","
	    "\"address\":\"aa:bb:cc:11:22:03\","
	    "\"class\":\"28:04\",\"type\":\"av\"}",
	    "a short class is refused");
	rejects_msg("{\"event\":\"device_found\","
	    "\"address\":\"aa:bb:cc:11:22:03\","
	    "\"class\":\"0x:04:3c\",\"type\":\"av\"}",
	    "a class that is not hex is refused");
}

/* B5's devices array, filled from the A4 store. */
static void
test_state_devices(void)
{
	static const uint8_t	 soundbar[BTMGR_ADDRESS_LEN] =
	    { 0x03, 0x22, 0x11, 0xcc, 0xbb, 0xaa };
	struct state		 st;
	struct proto_msg	 msg;

	printf("\nB5 devices\n");

	memset(&st, 0, sizeof(st));
	line_has(proto_state_event(&st), "\"devices\":[]",
	    "no stored device gives an empty array");

	st.ndevices = 1;
	memcpy(st.devices[0].address, soundbar, sizeof(soundbar));
	(void)strlcpy(st.devices[0].name, "Soundbar X900",
	    sizeof(st.devices[0].name));
	(void)strlcpy(st.devices[0].alias, "soundbar",
	    sizeof(st.devices[0].alias));
	(void)strlcpy(st.devices[0].type, "speaker",
	    sizeof(st.devices[0].type));
	line_has(proto_state_event(&st),
	    "\"devices\":[{\"address\":\"aa:bb:cc:11:22:03\","
	    "\"name\":\"Soundbar X900\",\"alias\":\"soundbar\","
	    "\"type\":\"speaker\"}]",
	    "a stored device is listed with address, name, alias and type");

	ok(decode_owned(proto_state_event(&st), &msg) == 0 && msg.has_state &&
	    msg.state.device_count == 1, "and decodes back as one device");
	ok(memcmp(&msg.state.devices[0].address, soundbar, sizeof(soundbar)) == 0,
	    "with its address");
	eq(msg.state.devices[0].name, "Soundbar X900", "its name");
	eq(msg.state.devices[0].alias, "soundbar", "its alias");
	eq(msg.state.devices[0].type, "speaker", "and its type");
	rejects_msg(STATE_HEAD "\"connections\":[],\"devices\":["
	    "{\"address\":\"aa:bb:cc:11:22:03\",\"alias\":\"soundbar\","
	    "\"type\":\"speaker\"}]}", "a device without a name is refused");

	ok(decode(STATE_HEAD "\"connections\":[]}", &msg) == 0 &&
	    msg.has_state && msg.state.device_count == 0,
	    "a state event from an older daemon, without devices, decodes");
	rejects_msg(STATE_HEAD "\"connections\":[],\"devices\":\"none\"}",
	    "a devices value that is not an array is refused");
	rejects_msg(STATE_HEAD "\"connections\":[],\"devices\":["
	    "{\"address\":\"aa:bb:cc:11:22:03\",\"name\":\"a\\u0000b\","
	    "\"alias\":\"soundbar\",\"type\":\"speaker\"}]}",
	    "a NUL inside a device name is refused");
	rejects_msg(STATE_HEAD "\"connections\":[],\"devices\":["
	    "{\"address\":\"aa:bb:cc:11:22:03\\u0000x\",\"name\":\"a\","
	    "\"alias\":\"soundbar\",\"type\":\"speaker\"}]}",
	    "a NUL inside a device address is refused");

	test_state_line_fits();
}

/* B1.3. A quote costs two bytes on the line, the most any byte can now. */
static void
test_state_line_fits(void)
{
	struct state	 st;
	char		*line;
	int		 i;

	memset(&st, 0, sizeof(st));
	st.adapter_present = 1;
	memset(st.adapter.name, '"', sizeof(st.adapter.name) - 1);
	(void)strlcpy(st.adapter.node, "ubt0hci", sizeof(st.adapter.node));

	st.nconns = BTMGR_MAX_CONNS;
	for (i = 0; i < st.nconns; i++)
		st.conns[i].handle = UINT16_MAX;

	st.ndevices = BTMGR_MAX_DEVICES;
	for (i = 0; i < st.ndevices; i++) {
		memset(st.devices[i].name, '"', sizeof(st.devices[i].name) - 1);
		memset(st.devices[i].alias, '"',
		    sizeof(st.devices[i].alias) - 1);
		memset(st.devices[i].type, '"', sizeof(st.devices[i].type) - 1);
	}

	line = proto_state_event(&st);
	ok(line != NULL && strlen(line) <= BTMGR_LINE_MAX,
	    "the largest possible state event fits in a B1.3 line (%zu bytes)",
	    line == NULL ? 0 : strlen(line));
	free(line);
}

static void
test_scan_failed(void)
{
	struct proto_msg	 msg;
	char			*line;

	printf("\nB7.2 scan_failed\n");

	line = proto_scan_failed_event("controller reported status 0x0c");
	ok(line != NULL, "a scan_failed event encodes");
	if (line == NULL)
		return;

	eq(line, "{\"event\":\"scan_failed\","
	    "\"detail\":\"controller reported status 0x0c\"}\n",
	    "with its detail");

	ok(decode_owned(line, &msg) == 0 && msg.kind == PROTO_MSG_EVENT,
	    "and decodes as an event");
	eq(msg.event_name, "scan_failed", "named scan_failed");
	eq(msg.error_detail, "controller reported status 0x0c",
	    "with its detail decoded");

	rejects_msg("{\"event\":\"scan_failed\"}",
	    "a scan_failed without detail is refused");
}

static void
test_audio_events(void)
{
	struct proto_msg	 msg;
	bdaddr_t		 address;
	char			*added_line;
	char			*removed_line;

	printf("\nD1.7 audio_added and audio_removed\n");

	ok(bt_aton("00:11:22:33:44:55", &address) == 1, "address parses");

	added_line = proto_audio_event("audio_added", &address, "/dev/dsp_Speaker");
	ok(added_line != NULL, "an audio_added event encodes");
	if (added_line != NULL)
		eq(added_line, "{\"event\":\"audio_added\",\"address\":\"00:11:22:33:44:55\","
		    "\"device\":\"/dev/dsp_Speaker\"}\n", "with address and device");
	free(added_line);

	removed_line = proto_audio_event("audio_removed", &address, "/dev/dsp_Speaker");
	ok(removed_line != NULL, "an audio_removed event encodes");
	if (removed_line != NULL)
		eq(removed_line, "{\"event\":\"audio_removed\",\"address\":\"00:11:22:33:44:55\","
		    "\"device\":\"/dev/dsp_Speaker\"}\n", "with address and device");
	free(removed_line);

	ok(decode_owned(proto_audio_event("audio_added", &address, "/dev/dsp_Speaker"), &msg) == 0,
	    "the daemon's audio_added decodes");
	ok(msg.has_audio, "it carries the audio fields");
	ok(bdaddr_same(&msg.audio.address, &address), "with the address");
	eq(msg.audio.device, "/dev/dsp_Speaker", "and the device");

	ok(decode_owned(proto_audio_event("audio_removed", &address, "/dev/dsp_Speaker"), &msg) == 0,
	    "the daemon's audio_removed decodes");
	ok(msg.has_audio, "it carries the audio fields too");
	ok(bdaddr_same(&msg.audio.address, &address), "with the address too");
	eq(msg.audio.device, "/dev/dsp_Speaker", "and the device too");

	rejects_msg("{\"event\":\"audio_added\",\"address\":\"00:11:22:33:44:55\"}", "audio_added without device");
	rejects_msg("{\"event\":\"audio_added\",\"address\":\"00:11:22:33:44:55\",\"device\":\"\"}",
	    "audio_added with an empty device");
	rejects_msg("{\"event\":\"audio_added\",\"address\":\"nope\",\"device\":\"/dev/dsp_Speaker\"}",
	    "audio_added with a bad address");
}

int
main(void)
{

	test_envelope();
	test_address();
	test_scalars();
	test_scan();
	test_pin();
	test_name();
	test_encode();
	test_decode();
	test_device_found();
	test_scan_failed();
	test_audio_events();
	test_state_devices();

	if (btmgr_mc_report() != 0) {
		printf("memcheck: allocations still live\n");
		failures++;
	}

	printf("\n%d checks, %d failures\n", checks, failures);

	return (failures != 0);
}
