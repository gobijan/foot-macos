#pragma once

/*
 * Files for another machine (footd --bridge there): what's dropped on
 * a window of that machine's, or pasted there as a file, is the Mac's.
 * It's copied to the machine, into a folder of foot's ("dropped", next
 * to footd's socket), and its path there is what the window pastes: a
 * screenshot for an agent on a server is a file the agent can read.
 *
 * A file keeps its name; one with that name that's there already isn't
 * replaced (this one's gets a number). What was dropped long ago is
 * removed (UPLOAD_KEPT_DAYS): they're copies.
 */

#include <stdbool.h>
#include <stddef.h>

#define UPLOAD_KEPT_DAYS 30
#define UPLOAD_MAX_SIZE ((size_t)4 << 30)

struct upload;

/*
 * A file named as 'name' (its last component) is written, in 'folder'
 * (created). NULL: it can't be ('error': why; a constant, or
 * strerror()'s).
 */
struct upload *upload_begin(const char *folder, const char *name, const char **error);

/* More of it. False: it failed (the upload is to be cancelled) */
bool upload_write(struct upload *upload, const void *data, size_t len, const char **error);

/* That's all of it: its path (malloc:ed), or NULL. The upload is freed */
char *upload_finish(struct upload *upload, const char **error);

/* What's written of it is removed, and the upload freed (NULL: nothing) */
void upload_cancel(struct upload *upload);
