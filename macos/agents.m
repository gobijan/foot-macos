#import "app.h"

#define LOG_MODULE "agents"
#define LOG_ENABLE_DBG 0
#include "log.h"

#include "agents-install.h"

/*
 * foot > Set Up foot for Agents…: the coding agents that are there get
 * a skill, a short file (agents/SKILL.md) that says what foot @ is of
 * use for, and to run `foot @ skill` for how: foot's own guide
 * (agents/guide.md, printed by control-client.c), as this version has
 * it. So the file stays as it is when foot is updated.
 *
 * Which agents, and where: agents-install.c (also `foot @ skill
 * --install`, for a server's). Here: what was done, in a window.
 */

static NSString *
list(NSArray<NSString *> *names)
{
    if (names.count <= 1)
        return names.firstObject;

    NSArray<NSString *> *first = [names subarrayWithRange:NSMakeRange(0, names.count - 1)];
    return [NSString stringWithFormat:@"%@ and %@",
            [first componentsJoinedByString:@", "], names.lastObject];
}

static NSArray<NSString *> *
strings(const char *const *items, size_t count)
{
    NSMutableArray<NSString *> *array = [NSMutableArray array];
    for (size_t i = 0; i < count; i++)
        [array addObject:@(items[i])];
    return array;
}

void
agents_set_up(void)
{
    struct agents_set_up result;
    agents_install(&result);

    NSArray<NSString *> *ready = strings(result.ready, result.ready_count);
    NSArray<NSString *> *foreign = strings(result.foreign, result.foreign_count);
    NSArray<NSString *> *failed = strings(result.failed, result.failed_count);
    NSArray<NSString *> *where =
        strings((const char *const *)result.where, result.where_count);
    agents_install_free(&result);

    NSAlert *alert = [[NSAlert alloc] init];
    NSMutableArray<NSString *> *text = [NSMutableArray array];

    if (ready.count > 0) {
        alert.messageText = [NSString stringWithFormat:@"%@ can use Shoe now", list(ready)];
        [text addObject:
            @"In Shoe, an agent can open splits, tabs and windows, run commands there, "
            @"and read what they show. It knows how from its next session on."];
        [text addObject:[NSString stringWithFormat:@"To undo this, delete %@.", list(where)]];
        [text addObject:
            @"For agents on a server: run shoe @ skill --install in a window there."];
    } else if (foreign.count == 0 && failed.count == 0) {
        alert.messageText = @"No agent found";
        [text addObject:
            @"Shoe looked for Claude Code, Codex, opencode and Pi. "
            @"Choose this again once one of them is installed."];
    } else
        alert.messageText = @"Shoe wasn't set up for agents";

    if (foreign.count > 0) {
        [text addObject:[NSString stringWithFormat:
            @"%@ already %@ a skill named shoe that isn't this one. It was left as it is.",
            list(foreign), foreign.count > 1 ? @"have" : @"has"]];
    }
    if (failed.count > 0) {
        alert.alertStyle = NSAlertStyleWarning;
        [text addObject:[NSString stringWithFormat:
            @"The skill for %@ couldn't be written.", list(failed)]];
    }

    alert.informativeText = [text componentsJoinedByString:@"\n\n"];
    [alert runModal];
}
