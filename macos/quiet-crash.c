/*
 * Tests' foot ($FOOT_QUIET_CRASH): a failed assertion, a failed unit
 * test or a crash ends it with the signal's exit status, as a shell
 * would say it (134 for abort()), and without macOS' report of a
 * crash.
 *
 * A test's foot is "foot" for macOS too (its bundle identifier): what
 * fails in a test would be a "foot quit unexpectedly" window for
 * whoever sits at the Mac, one for each time, with a button that opens
 * the application.
 *
 * Before the unit tests, which are initializers too (UNITTEST): this
 * file is the first of foot's sources (macos/meson.build), and an
 * executable's initializers run in the order it's linked in.
 */

#include <signal.h>
#include <stdlib.h>
#include <unistd.h>

static void
quiet(int sig)
{
    /* (What failed was logged before, if the log was set up by then) */
    static const char msg[] =
        "foot: ended by a signal, without a crash report ($FOOT_QUIET_CRASH); "
        "128 + the signal is the exit status\n";
    (void)!write(STDERR_FILENO, msg, sizeof(msg) - 1);
    _exit(128 + sig);
}

__attribute__((constructor))
static void
quiet_crash_init(void)
{
    const char *enabled = getenv("FOOT_QUIET_CRASH");
    if (enabled == NULL || enabled[0] == '\0')
        return;

    static const int signals[] = {SIGABRT, SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGFPE};

    for (size_t i = 0; i < sizeof(signals) / sizeof(signals[0]); i++) {
        /* Not a sanitizer's (it reports what it found, and then aborts) */
        struct sigaction old;
        if (signals[i] != SIGABRT &&
            (sigaction(signals[i], NULL, &old) < 0 || old.sa_handler != SIG_DFL ||
             (old.sa_flags & SA_SIGINFO)))
        {
            continue;
        }
        signal(signals[i], &quiet);
    }
}
