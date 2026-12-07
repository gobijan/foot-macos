/*
 * foot @ COMMAND: the client of foot's remote control (control.h). It
 * sends the command to the running foot, and prints what that answers.
 */

#include "control.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <sys/socket.h>
#include <sys/un.h>

#include "session-protocol.h"
#include "xmalloc.h"

#include "agents-guide.h"
#include "agents-install.h"

extern char **environ;

static const char usage[] =
    "Usage: shoe @ COMMAND [OPTIONS...]\n"
    "\n"
    "Controls the running Shoe (the application). In a terminal of Shoe's, a\n"
    "command is for that terminal; elsewhere, for the focused one.\n"
    "\n"
    "Commands:\n"
    "  ls                      the terminals, as JSON: their ID, title, directory,\n"
    "                          program, size, and what the program says about itself\n"
    "                          (status); with --id, or --match: those\n"
    "  send-text [TEXT...]     types TEXT (\\r is Return; also \\n, \\t, \\e, \\\\, \\xHH),\n"
    "                          or with --stdin, what's read from there (as it is)\n"
    "                          With --paste: as from the clipboard (in one piece, for\n"
    "                          a program that knows of pasting: many lines aren't\n"
    "                          many Returns)\n"
    "  send-key KEY...         presses keys: enter, ctrl+c, shift+tab, up, f5, alt+x\n"
    "                          (as the program there expects them: its keyboard mode)\n"
    "  get-text                prints what the terminal shows; with --scrollback, all\n"
    "                          of it; with --command-output, the last command's output\n"
    "  focus                   brings the terminal to the front\n"
    "  set-title [TITLE]       its title, whatever the programs in it set; without\n"
    "                          one, theirs again\n"
    "  launch [COMMAND...]     a new terminal that runs COMMAND (none: the shell), in\n"
    "                          this directory and with this environment; prints its ID.\n"
    "                          --type=window (the default), tab or split: next to the\n"
    "                          terminal; --direction=right, down, left or up (a split);\n"
    "                          --cwd=DIR; --title=TITLE; --hold: stays when it exits;\n"
    "                          --keep-focus: the focus stays where it is (as it does\n"
    "                          for a program in a terminal that isn't the focused one)\n"
    "  close                   closes the terminal, as the menus' Close (which asks\n"
    "                          first, if something runs in it; not with --force)\n"
    "  wait                    until the terminal's program has exited (--id, or\n"
    "                          --match: which one): its exit status is this command's.\n"
    "                          launch --wait does both: it runs COMMAND in a new\n"
    "                          terminal, and exits as that does. --timeout=SECONDS:\n"
    "                          not for longer (the exit status is 124 then)\n"
    "  open URL                opens a web page in the browser: on the Mac, also from\n"
    "                          another machine (there, $BROWSER does that; a server\n"
    "                          of that machine's, as http://localhost:3000, is\n"
    "                          reached through Shoe)\n"
    ;

/* (In two: a string literal has a largest length) */
static const char usage_more[] =
    "  commands                what the menus (and the command palette) have\n"
    "  run COMMAND             one of them, by its title: e.g. shoe @ run New Tab\n"
    "  events                  what happens in the terminals from now on, a line of\n"
    "                          JSON each: opened, title, cwd, command-started,\n"
    "                          command-finished, status, bell, notification, exited,\n"
    "                          closed\n"
    "                          (with --id, or --match: in those). Until it's ended\n"
    "                          (Ctrl+C), or for --timeout=SECONDS\n"
    "  status STATE [TEXT...]  says how the program in the terminal is doing: its\n"
    "                          tab shows it, and who waits is counted in the Dock.\n"
    "                          working (--progress=0 to 100: how far), blocked (it\n"
    "                          waits for the user; --kind=permission, question or\n"
    "                          auth), done, error, idle; clear: nothing any more.\n"
    "                          TEXT: a line that says what, or why\n"
    "  skill                   how a coding agent uses all this: the guide that Shoe >\n"
    "                          Set Up Shoe for Agents... points them to\n"
    "  skill --install         the agents on this machine get that skill (on the Mac:\n"
    "                          Shoe > Set Up Shoe for Agents...; this is for a server)\n"
    "\n"
    "Options:\n"
    "  --id=ID                 the terminal (see ls)\n"
    "  --self                  the one this is called in (an error, elsewhere)\n"
    "  --focused               the focused one, in a terminal too\n"
    "  --match=FIELD:REGEX     those whose title, cwd, program, host or status (e.g.\n"
    "                          status:blocked) has a match of\n"
    "                          the regular expression (or id:ID): all of them for\n"
    "                          send-text, send-key, set-title, status and close, the first\n"
    "                          one for the others\n";

char *
control_socket_path(void)
{
    const char *env = getenv("SHOE_CONTROL_SOCKET");
    if (env != NULL && env[0] != '\0')
        return xstrdup(env);

    const char *home = getenv("HOME");
    if (home == NULL || home[0] != '/')
        return NULL;

    char *path = xasprintf("%s/Library/Application Support/shoe/control.sock", home);
    if (strlen(path) >= sizeof(((struct sockaddr_un *)NULL)->sun_path)) {
        free(path);
        return NULL;
    }
    return path;
}

static int
hex(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

/* In place; returns the length (the text may have NULs then) */
static size_t
unescape(char *text)
{
    char *out = text;
    for (const char *p = text; *p != '\0'; p++) {
        if (*p != '\\' || p[1] == '\0') {
            *out++ = *p;
            continue;
        }

        switch (*++p) {
        case 'n': *out++ = '\n'; break;
        case 'r': *out++ = '\r'; break;
        case 't': *out++ = '\t'; break;
        case 'e': *out++ = '\033'; break;
        case '\\': *out++ = '\\'; break;

        case 'x':
            if (hex(p[1]) >= 0 && hex(p[2]) >= 0) {
                *out++ = (char)(hex(p[1]) << 4 | hex(p[2]));
                p += 2;
                break;
            }
            /* FALLTHROUGH */

        default:
            *out++ = '\\';
            *out++ = *p;
            break;
        }
    }
    return out - text;
}

static char *
read_all(int fd, size_t *len)
{
    char *data = NULL;
    size_t size = 0;
    *len = 0;

    while (true) {
        if (*len == size) {
            size = size > 0 ? size * 2 : 65536;
            data = xrealloc(data, size);
        }

        const ssize_t n = read(fd, data + *len, size - *len);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return data;
        *len += n;
    }
}

static void
print_list(FILE *f, const char *const *names, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        fprintf(f, "%s%s", i == 0 ? "" : i + 1 == count ? " and " : ", ", names[i]);
    }
}

/*
 * skill --install: the agents on this machine get the skill (as foot >
 * Set Up foot for Agents… on the Mac; on a server, this is the way)
 */
static int
install_skill(void)
{
    struct agents_set_up result;
    agents_install(&result);

    if (result.ready_count > 0) {
        print_list(stdout, result.ready, result.ready_count);
        printf(" can use Shoe now: from %s next session on.\nTo undo this, delete ",
               result.ready_count > 1 ? "their" : "its");
        print_list(stdout, (const char *const *)result.where, result.where_count);
        printf(".\n");
    }
    if (result.foreign_count > 0) {
        print_list(stderr, result.foreign, result.foreign_count);
        fprintf(stderr, " already %s a skill named shoe that isn't this one. "
                        "It was left as it is.\n", result.foreign_count > 1 ? "have" : "has");
    }
    if (result.failed_count > 0) {
        fprintf(stderr, "The skill for ");
        print_list(stderr, result.failed, result.failed_count);
        fprintf(stderr, " couldn't be written.\n");
    }
    if (result.ready_count + result.foreign_count + result.failed_count == 0) {
        fprintf(stderr, "No agent found: Shoe looked for Claude Code, Codex, opencode and Pi.\n"
                        "Run this again once one of them is installed.\n");
    }

    const bool ok = result.ready_count > 0 && result.failed_count == 0;
    agents_install_free(&result);
    return fflush(stdout) == 0 && ok ? EXIT_SUCCESS : EXIT_FAILURE;
}

/* 'via_footd': footd is asked (COMMAND), for the foot that shows this session */
static int
run(int argc, char *const *argv, bool via_footd)
{
    if (argc == 0 || strcmp(argv[0], "--help") == 0 || strcmp(argv[0], "-h") == 0 ||
        strcmp(argv[0], "help") == 0)
    {
        fputs(usage, argc == 0 ? stderr : stdout);
        fputs(usage_more, argc == 0 ? stderr : stdout);
        return argc == 0 ? EXIT_FAILURE : EXIT_SUCCESS;
    }

    /* The guide is this foot's own: also without the application */
    if (strcmp(argv[0], "skill") == 0) {
        if (argc == 2 && strcmp(argv[1], "--install") == 0)
            return install_skill();
        if (argc != 1) {
            fprintf(stderr, "shoe @: skill: it's skill, or skill --install\n");
            return EXIT_FAILURE;
        }
        fputs(agents_guide, stdout);
        return fflush(stdout) == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
    }

    /*
     * send-text's text is the data: what's typed, as bytes. The rest
     * is the application's to make sense of
     */
    const bool send_text = strcmp(argv[0], "send-text") == 0;
    const bool launch = strcmp(argv[0], "launch") == 0;
    const bool events = strcmp(argv[0], "events") == 0;
    const bool wait = strcmp(argv[0], "wait") == 0 || events;
    double timeout = -1.;
    bool in_command = false;    /* launch's COMMAND: its options are its own */
    const char **args = xcalloc(argc + 2, sizeof(args[0]));
    size_t arg_count = 0;
    char *data = NULL;
    size_t data_len = 0;
    bool from_stdin = false;
    bool end_of_options = false;
    char *launch_cwd = NULL;
    char *path = NULL;
    struct session_conn conn = {.fd = -1};
    int status = EXIT_FAILURE;

    for (int i = 0; i < argc; i++) {
        if (send_text && i > 0 && !end_of_options && strcmp(argv[i], "--") == 0) {
            end_of_options = true;
            continue;
        }
        const bool option = i == 0 ||
            (!end_of_options && strncmp(argv[i], "--", 2) == 0 && argv[i][2] != '\0');
        if (launch && i > 0 && !option)
            in_command = true;

        /* How long this waits: not the application's to know */
        if ((wait || (launch && !in_command)) && strncmp(argv[i], "--timeout=", 10) == 0) {
            char *end;
            timeout = strtod(argv[i] + 10, &end);
            if (end == argv[i] + 10 || *end != '\0' || !(timeout >= 0.) || timeout > 1e9) {
                fprintf(stderr, "shoe @: %s: it's --timeout=SECONDS\n", argv[i]);
                goto out;
            }
            continue;
        }

        if (send_text && !end_of_options && strcmp(argv[i], "--stdin") == 0)
            from_stdin = true;
        else if (!send_text || option) {
            args[arg_count++] = argv[i];

            /* --id ID */
            if (!end_of_options &&
                (strcmp(argv[i], "--id") == 0 || strcmp(argv[i], "--match") == 0) &&
                i + 1 < argc)
            {
                args[arg_count++] = argv[++i];
            }

            /*
             * launch's command runs here, as far as the application is
             * concerned: in this directory, with this environment
             */
            if (launch && i == 0) {
                char *cwd = getcwd(NULL, 0);
                if (cwd != NULL)
                    args[arg_count++] = launch_cwd = xasprintf("--client-cwd=%s", cwd);
                free(cwd);
            }
        } else {
            const size_t len = strlen(argv[i]);
            data = xrealloc(data, data_len + len + 2);
            if (data_len > 0)
                data[data_len++] = ' ';
            memcpy(data + data_len, argv[i], len + 1);
            data_len += len;
        }
    }

    /*
     * (On another machine: what's launched is that machine's, and so is its
     * environment: the one its sessions get there, as its windows')
     */
    const bool remote = getenv("SHOE_REMOTE") != NULL;
    if (launch && via_footd && remote)
        ;
    else if (launch) {
        for (char **e = environ; *e != NULL; e++) {
            const size_t len = strlen(*e) + 1;
            data = xrealloc(data, data_len + len);
            memcpy(data + data_len, *e, len);
            data_len += len;
        }
    } else if (from_stdin) {
        free(data);
        data = read_all(STDIN_FILENO, &data_len);
    } else if (data != NULL)
        data_len = unescape(data);

    /* The session this is called in: shoed's to find its window by */
    uint64_t session = 0;
    if (via_footd) {
        const char *id = getenv("SHOE_SESSION");
        char *end = NULL;
        errno = 0;
        session = id != NULL ? strtoull(id, &end, 16) : 0;
        if (id == NULL || end == id || *end != '\0' || errno != 0 || session == 0) {
            fprintf(stderr, "shoe @: not in a terminal of Shoe's\n");
            goto out;
        }
    }

    const char *footd_socket = getenv("SHOED_SOCKET");
    path = !via_footd ? control_socket_path()
        : footd_socket != NULL && footd_socket[0] != '\0' ? xstrdup(footd_socket)
        : session_socket_path();
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    if (path == NULL || strlen(path) >= sizeof(addr.sun_path)) {
        fprintf(stderr, "shoe @: no socket to reach Shoe on\n");
        goto out;
    }
    strcpy(addr.sun_path, path);

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0 || connect(fd, (const struct sockaddr *)&addr, sizeof(addr)) < 0 ||
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK) < 0)
    {
        if (via_footd)
            fprintf(stderr, "shoe @: shoed, which would ask Shoe, isn't running here\n");
        else if (errno == ENOENT || errno == ECONNREFUSED) {
            fprintf(stderr, "shoe @: Shoe isn't running "
                    "(the application; or macos-remote-control=no)\n");
        } else
            fprintf(stderr, "shoe @: %s: %s\n", path, strerror(errno));
        if (fd >= 0)
            close(fd);
        goto out;
    }

    session_conn_init(&conn, fd);

    struct session_msg msg = {0};
    bool ok = true;
    if (via_footd) {
        session_msg_begin(&msg, SESSION_MSG_HELLO);
        session_msg_u32(&msg, SESSION_PROTOCOL_VERSION);
        session_msg_i32(&msg, getpid());
        session_msg_u32(&msg, 0);
        ok = session_conn_send(&conn, &msg, -1);
        session_msg_free(&msg);

        session_msg_begin(&msg, SESSION_MSG_COMMAND);
        session_msg_u64(&msg, 1);
        session_msg_u64(&msg, session);
    } else
        session_msg_begin(&msg, CONTROL_MSG_REQUEST);
    session_msg_strv(&msg, args);
    session_msg_blob(&msg, data, data_len);
    ok = ok && session_conn_send(&conn, &msg, -1);
    session_msg_free(&msg);

    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);

    bool answered = false;
    while (ok && !answered) {
        /* --timeout: what's left of it */
        int left = -1;
        if (timeout >= 0.) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            const double ms = (timeout - (now.tv_sec - start.tv_sec) -
                               (now.tv_nsec - start.tv_nsec) / 1e9) * 1000.;
            if (ms <= 0.) {
                if (events)     /* That long was asked for */
                    status = EXIT_SUCCESS;
                else {
                    fprintf(stderr, "shoe @: %s: still running after %g s\n",
                            argv[0], timeout);
                    status = 124;   /* As timeout(1) */
                }
                goto out;
            }
            left = ms < INT_MAX ? (int)ms + 1 : INT_MAX;
        }

        struct pollfd pfd = {
            .fd = fd,
            .events = POLLIN | (session_conn_has_output(&conn) ? POLLOUT : 0),
        };
        const int ready = poll(&pfd, 1, left);
        if (ready < 0) {
            ok = errno == EINTR;
            continue;
        }
        if (ready == 0)
            continue;

        if ((pfd.revents & POLLOUT) && !session_conn_flush(&conn))
            break;
        if (!(pfd.revents & (POLLIN | POLLHUP)))
            continue;

        bool eof;
        ok = session_conn_read(&conn, &eof);

        uint32_t type;
        struct session_reader r;
        bool error;
        while (!answered && session_conn_next(&conn, &type, &r, &error)) {
            if (via_footd) {
                /* An older footd doesn't know what's asked of it */
                if (type == SESSION_MSG_WELCOME) {
                    session_read_u32(&r);
                    session_read_i32(&r);
                    const uint32_t features = session_read_more(&r) ? session_read_u32(&r) : 0;
                    if (!(features & SESSION_FEATURE_COMMAND)) {
                        fprintf(stderr, "shoe @: shoed here is an older one, "
                                        "which doesn't ask Shoe\n");
                        goto out;
                    }
                    continue;
                }
                if (type != SESSION_MSG_COMMANDED)
                    continue;

                /* As the application's own, but for its number, and whether more follows */
                session_read_u64(&r);
                type = session_read_u8(&r) ? CONTROL_MSG_REPLY : CONTROL_MSG_OUTPUT;
                if (type == CONTROL_MSG_OUTPUT)
                    session_read_i32(&r);
            }

            /* As it comes: each is a line (events) */
            if (type == CONTROL_MSG_OUTPUT) {
                size_t len;
                const void *output = session_read_blob(&r, &len);
                if (!r.ok || fwrite(output, 1, len, stdout) != len || fflush(stdout) != 0)
                    goto out;
                continue;
            }

            if (type != CONTROL_MSG_REPLY)
                continue;

            answered = true;
            const int code = session_read_i32(&r);
            size_t len;
            const void *output = session_read_blob(&r, &len);
            char *message = session_read_str(&r);
            if (!r.ok) {
                free(message);
                break;
            }

            fwrite(output, 1, len, stdout);
            if (message != NULL && message[0] != '\0')
                fprintf(stderr, "shoe @: %s\n", message);
            free(message);
            status = code;
        }
        if (error) {
            fprintf(stderr, "shoe @: malformed answer\n");
            goto out;
        }
    }

    if (!answered)
        fprintf(stderr, "shoe @: Shoe didn't answer\n");

out:
    if (conn.fd >= 0)
        session_conn_close(&conn);
    free(args);
    free(data);
    free(launch_cwd);
    free(path);
    return fflush(stdout) == 0 ? status : EXIT_FAILURE;
}

int
control_client(int argc, char *const *argv)
{
    const int notified = notify_detached(argc, argv);
    if (notified >= 0)
        return notified;

    const char *remote = getenv("SHOE_REMOTE");
    return run(argc, argv, remote != NULL && remote[0] != '\0' && getenv("SHOE_SESSION") != NULL);
}

int
control_client_via_footd(int argc, char *const *argv)
{
    return run(argc, argv, true);
}
