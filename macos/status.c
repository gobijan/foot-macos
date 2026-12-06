#include "status.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base64.h"
#include "terminal.h"
#include "xmalloc.h"

/* The protocol's limits: a report beyond one of them is ignored as a whole */
#define MAX_SEQUENCE 4096
#define MAX_KEY 16
#define MAX_MSG_ENCODED 2732
#define MAX_MSG 2048
#define MAX_TITLE_ENCODED 256
#define MAX_TITLE 192
#define MAX_APP 32
#define MAX_ID 128
#define MAX_SEGMENT 32
#define MAX_LEVELS 8
#define MAX_RECORDS 256

struct status {
    struct status_record *records;
    size_t count;
    unsigned long serial;

    /* There was an OSC 7501 report: OSC 9;4 isn't taken any more (until a reset) */
    bool reported;
};

static const char *const states[] = {
    [STATUS_NONE] = "none",
    [STATUS_IDLE] = "idle",
    [STATUS_WORKING] = "working",
    [STATUS_DONE] = "done",
    [STATUS_BLOCKED] = "blocked",
    [STATUS_ERROR] = "error",
};

static const char *const kinds[] = {
    [STATUS_KIND_NONE] = "",
    [STATUS_KIND_PERMISSION] = "permission",
    [STATUS_KIND_QUESTION] = "question",
    [STATUS_KIND_AUTH] = "auth",
};

const char *
status_state_name(enum status_state state)
{
    return states[state];
}

const char *
status_kind_name(enum status_kind kind)
{
    return kinds[kind];
}

static struct status *
status_of(const struct terminal *term, bool create)
{
    struct wl_window *win = term->window;
    if (win == NULL)
        return NULL;

    if (win->status == NULL && create)
        win->status = xcalloc(1, sizeof(*win->status));
    return win->status;
}

static void
record_free(struct status_record *record)
{
    free(record->id);
    free(record->app);
    free(record->title);
    free(record->msg);
}

void
status_free(struct status *status)
{
    if (status == NULL)
        return;

    for (size_t i = 0; i < status->count; i++)
        record_free(&status->records[i]);
    free(status->records);
    free(status);
}

static void
remove_at(struct status *status, size_t i)
{
    record_free(&status->records[i]);
    memmove(&status->records[i], &status->records[i + 1],
            (status->count - i - 1) * sizeof(status->records[0]));
    status->count--;
}

static struct status_record *
find(const struct status *status, const char *id)
{
    for (size_t i = 0; i < status->count; i++) {
        if (strcmp(status->records[i].id, id) == 0)
            return &status->records[i];
    }
    return NULL;
}

static bool
same_text(const char *a, const char *b)
{
    return a == NULL || b == NULL ? a == b : strcmp(a, b) == 0;
}

/* The record 'id', and those beneath it; NULL: all. Whether there were any */
static bool
clear(struct status *status, const char *id)
{
    const size_t len = id != NULL ? strlen(id) : 0;
    bool any = false;

    for (size_t i = status->count; i-- > 0;) {
        const char *it = status->records[i].id;
        if (id == NULL || id[0] == '\0' ||
            (strncmp(it, id, len) == 0 && (it[len] == '\0' || it[len] == '/')))
        {
            remove_at(status, i);
            any = true;
        }
    }
    return any;
}

/* All but what's done or failed (or those only). Whether there were any */
static bool
drop(struct status *status, bool finished)
{
    bool any = false;
    for (size_t i = status->count; i-- > 0;) {
        const enum status_state state = status->records[i].state;
        if ((state == STATUS_DONE || state == STATUS_ERROR) == finished) {
            remove_at(status, i);
            any = true;
        }
    }
    return any;
}

/* 'record' (its strings are the status' from now on) is what's said for its ID */
static void
set(struct terminal *term, struct status *status, struct status_record *record)
{
    struct status_record *old = find(status, record->id);

    if (old != NULL &&
        old->state == record->state && old->kind == record->kind &&
        old->progress == record->progress && old->progress_only == record->progress_only &&
        same_text(old->app, record->app) && same_text(old->title, record->title) &&
        same_text(old->msg, record->msg))
    {
        record_free(record);
        return;
    }

    record->serial = ++status->serial;

    if (old != NULL) {
        record_free(old);
        *old = *record;
    } else {
        status->records = xreallocarray(
            status->records, status->count + 1, sizeof(status->records[0]));
        status->records[status->count++] = *record;
    }

    status_changed(term, record->quiet);
}

/*
 * OSC 7501
 */

static bool
is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

/* 's' without the whitespace around it (written to) */
static char *
trim(char *s)
{
    while (is_space(*s))
        s++;

    size_t len = strlen(s);
    while (len > 0 && is_space(s[len - 1]))
        s[--len] = '\0';
    return s;
}

static bool
is_key(const char *s)
{
    if (s[0] == '\0')
        return false;
    for (; *s != '\0'; s++) {
        if (*s < 'a' || *s > 'z')
            return false;
    }
    return true;
}

static bool
is_alnum(char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
}

static bool
is_value(const char *s)
{
    for (; *s != '\0'; s++) {
        if (!is_alnum(*s) && strchr("_.,+/=-", *s) == NULL)
            return false;
    }
    return true;
}

/* A program's name, and an ID's segment: [A-Za-z0-9_.+-]+ */
static bool
is_name(const char *s, size_t len)
{
    if (len == 0)
        return false;
    for (size_t i = 0; i < len; i++) {
        if (!is_alnum(s[i]) && strchr("_.+-", s[i]) == NULL)
            return false;
    }
    return true;
}

enum validity { VALID, MALFORMED, TOO_LARGE };

static enum validity
check_id(const char *id)
{
    if (strlen(id) > MAX_ID)
        return TOO_LARGE;

    size_t levels = 0;
    for (const char *segment = id;;) {
        const char *end = strchr(segment, '/');
        const size_t len = end != NULL ? (size_t)(end - segment) : strlen(segment);

        if (len > MAX_SEGMENT || ++levels > MAX_LEVELS)
            return TOO_LARGE;
        if (!is_name(segment, len))
            return MALFORMED;

        if (end == NULL)
            return VALID;
        segment = end + 1;
    }
}

/* Valid UTF-8, of one line: without control characters (C0, DEL, C1) */
static bool
is_text(const uint8_t *s, size_t len)
{
    for (size_t i = 0; i < len;) {
        const uint8_t c = s[i];
        size_t more;
        uint32_t cp;

        if (c < 0x80) {
            more = 0;
            cp = c;
        } else if ((c & 0xe0) == 0xc0) {
            more = 1;
            cp = c & 0x1f;
        } else if ((c & 0xf0) == 0xe0) {
            more = 2;
            cp = c & 0x0f;
        } else if ((c & 0xf8) == 0xf0) {
            more = 3;
            cp = c & 0x07;
        } else
            return false;

        if (more > len - i - 1)
            return false;
        for (size_t j = 1; j <= more; j++) {
            if ((s[i + j] & 0xc0) != 0x80)
                return false;
            cp = cp << 6 | (s[i + j] & 0x3f);
        }

        /* Encoded longer than needed, surrogates, beyond Unicode */
        static const uint32_t least[] = {0, 0x80, 0x800, 0x10000};
        if (cp < least[more] || (cp >= 0xd800 && cp <= 0xdfff) || cp > 0x10ffff)
            return false;

        if (cp < 0x20 || (cp >= 0x7f && cp <= 0x9f))
            return false;

        i += more + 1;
    }
    return true;
}

/* Base64 (its padding may be missing) of a line of text. False: it isn't, or it's too large */
static bool
decode_text(const char *value, size_t max_encoded, size_t max, char **text)
{
    *text = NULL;

    size_t len = strlen(value);
    if (len == 0)
        return true;
    if (len > max_encoded)
        return false;

    while (len > 0 && value[len - 1] == '=')
        len--;
    if (len % 4 == 1)
        return false;

    char padded[MAX_MSG_ENCODED + 4];
    memcpy(padded, value, len);
    while (len % 4 != 0)
        padded[len++] = '=';
    padded[len] = '\0';

    size_t size;
    char *decoded = base64_decode(padded, &size);
    if (decoded == NULL)
        return false;

    if (size > max || !is_text((const uint8_t *)decoded, size)) {
        free(decoded);
        return false;
    }

    decoded[size] = '\0';
    if (size == 0) {
        free(decoded);
        decoded = NULL;
    }

    *text = decoded;
    return true;
}

static void
answer_query(struct terminal *term)
{
    const char *terminator = term->vt.osc.bel ? "\a" : "\033\\";

    char reply[128];
    const int len = snprintf(
        reply, sizeof(reply),
        "\033]7501;?:states=idle,working,done,blocked,error:kinds=permission,question,auth%s",
        terminator);
    term_to_slave(term, reply, len);
}

void
wayl_program_status(struct terminal *term, const char *string)
{
    if (strlen(string) > MAX_SEQUENCE - strlen("\033]7501;\033\\"))
        return;

    char *report = xstrdup(string);
    const char *state_name = NULL, *id = "", *kind_name = NULL, *progress = NULL;
    const char *app = NULL, *title = NULL, *msg = NULL;
    bool kept = false;

    if (strcmp(trim(report), "?") == 0) {
        answer_query(term);
        free(report);
        return;
    }

    /* (A pair that isn't one is left out; the last one of a key is it) */
    for (char *pair = report, *next; pair != NULL; pair = next) {
        next = strchr(pair, ':');
        if (next != NULL)
            *next++ = '\0';

        char *equals = strchr(pair, '=');
        if (equals == NULL)
            continue;
        *equals = '\0';

        const char *key = trim(pair);
        const char *value = trim(equals + 1);
        if (strlen(key) > MAX_KEY)
            goto out;
        if (!is_key(key) || !is_value(value))
            continue;

        if (strcmp(key, "state") == 0)
            state_name = value;
        else if (strcmp(key, "id") == 0)
            id = value;
        else if (strcmp(key, "kind") == 0)
            kind_name = value;
        else if (strcmp(key, "progress") == 0)
            progress = value;
        else if (strcmp(key, "app") == 0)
            app = value;
        else if (strcmp(key, "title") == 0)
            title = value;
        else if (strcmp(key, "msg") == 0)
            msg = value;
        else if (strcmp(key, "foot") == 0)
            kept = strcmp(value, "kept") == 0;  /* status_snapshot()'s */
    }

    if (state_name == NULL)
        goto out;

    /* An ID that isn't one: not the program itself instead */
    if (id[0] != '\0' && check_id(id) != VALID)
        goto out;

    if (strcmp(state_name, "clear") == 0) {
        struct status *status = status_of(term, true);
        if (status == NULL)
            goto out;

        /* (A snapshot's first: there's nothing from before it) */
        status->reported = !kept;
        if (clear(status, id))
            status_changed(term, kept);
        goto out;
    }

    struct status_record record = {.progress = -1, .quiet = kept};

    for (enum status_state s = STATUS_IDLE; s <= STATUS_ERROR; s++) {
        if (strcmp(state_name, states[s]) == 0)
            record.state = s;
    }
    if (record.state == STATUS_NONE)
        goto out;

    if (record.state == STATUS_BLOCKED && kind_name != NULL) {
        for (enum status_kind k = STATUS_KIND_PERMISSION; k <= STATUS_KIND_AUTH; k++) {
            if (strcmp(kind_name, kinds[k]) == 0)
                record.kind = k;
        }
    }

    if ((record.state == STATUS_WORKING || record.state == STATUS_BLOCKED) &&
        progress != NULL && progress[0] != '\0' && strlen(progress) <= 3 &&
        strspn(progress, "0123456789") == strlen(progress) && atoi(progress) <= 100)
    {
        record.progress = atoi(progress);
    }

    if (app != NULL && strlen(app) > MAX_APP)
        goto out;

    char *title_text, *msg_text;
    if (!decode_text(title != NULL ? title : "", MAX_TITLE_ENCODED, MAX_TITLE, &title_text))
        goto out;
    if (!decode_text(msg != NULL ? msg : "", MAX_MSG_ENCODED, MAX_MSG, &msg_text)) {
        free(title_text);
        goto out;
    }

    struct status *status = status_of(term, true);
    if (status == NULL || (status->count >= MAX_RECORDS && find(status, id) == NULL)) {
        free(title_text);
        free(msg_text);
        goto out;
    }

    /* OSC 9;4's: no longer, with this */
    if (!status->reported) {
        status->reported = true;
        struct status_record *root = find(status, "");
        if (root != NULL && root->progress_only && id[0] != '\0') {
            remove_at(status, root - status->records);
            status_changed(term, kept);
        }
    }

    record.id = xstrdup(id);
    record.app = app != NULL && is_name(app, strlen(app)) ? xstrdup(app) : NULL;
    record.title = title_text;
    record.msg = msg_text;
    set(term, status, &record);

out:
    free(report);
}

/*
 * OSC 9;4;STATE;PROGRESS (ConEmu's; 'string': from the 4 on). States: 0
 * none, 1 that far, 2 failed, 3 working (how far isn't known), 4
 * paused. The other OSC 9;N aren't for foot.
 */
void
wayl_progress(struct terminal *term, const char *string)
{
    if (string[0] != '4' || (string[1] != ';' && string[1] != '\0'))
        return;

    int state = 0, progress = -1;
    if (string[1] == ';') {
        char *end;
        const long parsed = strtol(string + 2, &end, 10);
        if (end == string + 2 || (*end != '\0' && *end != ';') || parsed < 0 || parsed > 4)
            return;
        state = (int)parsed;

        if (*end == ';' && end[1] >= '0' && end[1] <= '9') {
            char *pend;
            const long value = strtol(end + 1, &pend, 10);
            if (*pend != '\0')
                return;
            progress = value > 100 ? 100 : (int)value;
        }
    }

    struct status *status = status_of(term, state != 0);
    if (status == NULL || status->reported)
        return;

    if (state == 0) {
        struct status_record *root = find(status, "");
        if (root != NULL) {
            remove_at(status, root - status->records);
            status_changed(term, false);
        }
        return;
    }

    struct status_record record = {
        .id = xstrdup(""),
        .state = state == 2 ? STATUS_ERROR : STATUS_WORKING,
        .progress = state == 3 || state == 2 ? -1 : progress,
        .progress_only = true,
    };
    set(term, status, &record);
}

/*
 * What ends them
 */

/* The shell's next prompt (OSC 133;A): what worked or waited doesn't any more */
void
wayl_prompt(struct terminal *term)
{
    status_exited(term);
}

void
status_exited(struct terminal *term)
{
    struct status *status = status_of(term, false);
    if (status != NULL && drop(status, false))
        status_changed(term, false);
}

/* A full reset (RIS) */
void
wayl_hard_reset(struct terminal *term)
{
    struct status *status = status_of(term, false);
    if (status == NULL)
        return;

    status->reported = false;
    if (clear(status, NULL))
        status_changed(term, false);
}

bool
status_seen(struct terminal *term)
{
    struct status *status = status_of(term, false);
    if (status == NULL || !drop(status, true))
        return false;

    /* (What's said next is news again) */
    struct status_record now;
    term->window->status_told = status_get(term, &now) ? now.state : STATUS_NONE;
    return true;
}

bool
status_to_tell(struct terminal *term, bool quiet, const char **title, char **body)
{
    struct wl_window *win = term->window;
    if (win == NULL)
        return false;

    struct status_record status;
    const enum status_state state = status_get(term, &status) ? status.state : STATUS_NONE;
    if (state == (enum status_state)win->status_told)
        return false;
    win->status_told = state;

    if (quiet || state == STATUS_NONE || status.progress_only)
        return false;

    switch (state) {
    case STATUS_BLOCKED:
        *title = status.kind == STATUS_KIND_PERMISSION ? "Permission needed"
               : status.kind == STATUS_KIND_QUESTION ? "A question for you"
               : status.kind == STATUS_KIND_AUTH ? "Sign-in needed"
               : "Waiting for you";
        break;
    case STATUS_DONE:  *title = "Done"; break;
    case STATUS_ERROR: *title = "Failed"; break;
    default:           return false;
    }

    /* Which terminal: its title, and what the program says */
    const char *where = term->window_title != NULL ? term->window_title : "";
    const char *text = status.msg != NULL ? status.msg : status.title;
    *body = xasprintf("%s%s%s", where, where[0] != '\0' && text != NULL ? "\n" : "",
                      text != NULL ? text : "");
    return true;
}

/*
 * What there is
 */

size_t
status_records(const struct terminal *term, const struct status_record **records)
{
    const struct status *status = status_of(term, false);
    if (status == NULL || status->count == 0) {
        *records = NULL;
        return 0;
    }

    *records = status->records;
    return status->count;
}

static int
urgency(enum status_state state)
{
    switch (state) {
    case STATUS_BLOCKED: return 4;
    case STATUS_ERROR:   return 3;
    case STATUS_WORKING: return 2;
    case STATUS_DONE:    return 1;
    case STATUS_IDLE:
    case STATUS_NONE:    break;
    }
    return 0;
}

bool
status_get(const struct terminal *term, struct status_record *summary)
{
    const struct status *status = status_of(term, false);
    if (status == NULL || status->count == 0)
        return false;

    const struct status_record *most = &status->records[0];
    for (size_t i = 1; i < status->count; i++) {
        const struct status_record *it = &status->records[i];
        const int more = urgency(it->state) - urgency(most->state);
        if (more > 0 || (more == 0 && it->serial > most->serial))
            most = it;
    }

    *summary = *most;

    /* The program's name: its own, or else that of what it's part of */
    char id[MAX_ID + 1];
    snprintf(id, sizeof(id), "%s", most->id);
    while (summary->app == NULL && id[0] != '\0') {
        char *slash = strrchr(id, '/');
        if (slash != NULL)
            *slash = '\0';
        else
            id[0] = '\0';

        const struct status_record *parent = find(status, id);
        if (parent != NULL)
            summary->app = parent->app;
    }
    return true;
}

/*
 * A snapshot
 */

struct text {
    char *data;
    size_t len;
};

static void __attribute__((format(printf, 2, 3)))
append(struct text *text, const char *fmt, ...)
{
    va_list va;
    va_start(va, fmt);
    char *more = xvasprintf(fmt, va);
    va_end(va);

    const size_t len = strlen(more);
    text->data = xrealloc(text->data, text->len + len + 1);
    memcpy(text->data + text->len, more, len + 1);
    text->len += len;
    free(more);
}

/* (base64_encode() is for whole groups of three bytes; the rest: base64_encode_final()) */
static char *
encode_text(const char *text)
{
    const size_t len = strlen(text);
    const size_t whole = len - len % 3;

    char *groups = base64_encode((const uint8_t *)text, whole);
    if (groups == NULL)
        return xstrdup("");

    char last[5] = "";
    if (len > whole)
        base64_encode_final((const uint8_t *)text + whole, len - whole, last);

    char *encoded = xstrjoin(groups, last);
    free(groups);
    return encoded;
}

static void
append_text(struct text *text, const char *key, const char *value)
{
    if (value == NULL)
        return;

    char *encoded = encode_text(value);
    append(text, ":%s=%s", key, encoded);
    free(encoded);
}

char *
status_snapshot(const struct terminal *term)
{
    const struct status *status = status_of(term, false);
    struct text text = {0};

    /* Whatever the window's terminal had: this instead */
    append(&text, "\033]7501;state=clear:foot=kept\033\\");

    /* (That there were reports: OSC 9;4 isn't taken) */
    if (status != NULL && status->reported)
        append(&text, "\033]7501;state=clear\033\\");

    /* Replay in ascending serial order so equal-urgency tie-breaking is preserved */
    const size_t count = status != NULL ? status->count : 0;
    size_t *order = count > 0 ? xmalloc(count * sizeof(order[0])) : NULL;
    for (size_t i = 0; i < count; i++)
        order[i] = i;
    for (size_t i = 1; i < count; i++) {
        const size_t idx = order[i];
        size_t j = i;
        while (j > 0 && status->records[order[j - 1]].serial > status->records[idx].serial) {
            order[j] = order[j - 1];
            j--;
        }
        order[j] = idx;
    }

    for (size_t i = 0; i < count; i++) {
        const struct status_record *record = &status->records[order[i]];

        if (record->progress_only) {
            if (record->state == STATUS_ERROR)
                append(&text, "\033]9;4;2\033\\");
            else if (record->progress < 0)
                append(&text, "\033]9;4;3\033\\");
            else
                append(&text, "\033]9;4;1;%d\033\\", record->progress);
            continue;
        }

        append(&text, "\033]7501;state=%s", states[record->state]);
        if (record->id[0] != '\0')
            append(&text, ":id=%s", record->id);
        if (record->kind != STATUS_KIND_NONE)
            append(&text, ":kind=%s", kinds[record->kind]);
        if (record->progress >= 0)
            append(&text, ":progress=%d", record->progress);
        if (record->app != NULL)
            append(&text, ":app=%s", record->app);
        append_text(&text, "title", record->title);
        append_text(&text, "msg", record->msg);
        append(&text, ":foot=kept\033\\");
    }
    free(order);

    return text.data;
}
