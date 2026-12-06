#pragma once

/*
 * Files for a window on another machine (macos/upload.m): what's
 * dropped there, or pasted as a file, is on the Mac. It's copied to
 * that machine (footd there: footd-upload.h), and its path there is
 * what's pasted: a screenshot, for an agent on a server.
 */

#include <stdbool.h>

struct terminal;

#if defined(__OBJC__)
#import <AppKit/AppKit.h>

/*
 * What's dropped on the terminal ('pasteboard': the drag's), or pasted
 * there: files, or a picture that's nothing else (a screenshot: it gets
 * a file of its own). Copied to the terminal's machine, then pasted as
 * the paths there. False: nothing of that, or the terminal isn't on
 * another machine (the Mac's own paths are right, and text is text).
 */
bool upload_from(struct terminal *term, NSPasteboard *pasteboard);
#endif

/* Paste: upload_from() the clipboard */
bool upload_paste(struct terminal *term);
