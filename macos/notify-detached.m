#import <Foundation/Foundation.h>
#import <UserNotifications/UserNotifications.h>

#include <string.h>

#include "control.h"

/*
 * foot @ --notify SESSION TITLE [BODY]
 *
 * What footd runs when a program of a session that no window shows has
 * something for the user (foot has quit, and an agent is done; the
 * quake terminal that hasn't been shown since foot started): footd is
 * no application, and has no notifications of its own. This is foot's
 * binary in foot.app, so the notification is foot's: with its icon, and
 * a click opens foot, with the session's window (notifications.m).
 *
 * It never asks for the permission: this process is gone at once, and
 * macOS turns notifications off for good when the one that asks exits
 * (see notifications.m). Without it (foot hasn't shown one yet, or
 * they're turned off), there's none.
 */

/* What's waited for an answer of Notification Center's */
#define SECONDS 5

int
notify_detached(int argc, char *const *argv)
{
    if (argc < 1 || strcmp(argv[0], "--notify") != 0)
        return -1;
    if (argc < 3 || argc > 4)
        return 2;

    @autoreleasepool {
        /* UNUserNotificationCenter throws an exception outside of a bundle */
        if (NSBundle.mainBundle.bundleIdentifier == nil)
            return 1;

        NSString *session = @(argv[1]);
        NSString *title = @(argv[2]);
        NSString *body = argc > 3 ? @(argv[3]) : @"";
        if (session == nil || title == nil || body == nil)
            return 1;

        UNUserNotificationCenter *center = [UNUserNotificationCenter currentNotificationCenter];
        dispatch_semaphore_t answered = dispatch_semaphore_create(0);

        __block BOOL allowed = NO;
        [center getNotificationSettingsWithCompletionHandler:^(UNNotificationSettings *settings) {
            allowed = settings.authorizationStatus == UNAuthorizationStatusAuthorized ||
                settings.authorizationStatus == UNAuthorizationStatusProvisional;
            dispatch_semaphore_signal(answered);
        }];
        if (dispatch_semaphore_wait(
                answered, dispatch_time(DISPATCH_TIME_NOW, SECONDS * NSEC_PER_SEC)) != 0 ||
            !allowed)
        {
            return 1;
        }

        UNMutableNotificationContent *content = [[UNMutableNotificationContent alloc] init];
        content.title = title;
        content.body = body;
        content.sound = [UNNotificationSound defaultSound];
        content.userInfo = @{@"session": session};

        /* One for a session: what it says now replaces what it said before */
        UNNotificationRequest *request = [UNNotificationRequest
            requestWithIdentifier:[@"session-" stringByAppendingString:session]
                          content:content
                          trigger:nil];

        __block BOOL shown = NO;
        [center addNotificationRequest:request withCompletionHandler:^(NSError *error) {
            shown = error == nil;
            dispatch_semaphore_signal(answered);
        }];
        if (dispatch_semaphore_wait(
                answered, dispatch_time(DISPATCH_TIME_NOW, SECONDS * NSEC_PER_SEC)) != 0)
        {
            return 1;
        }
        return shown ? 0 : 1;
    }
}
