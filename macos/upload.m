#import "upload.h"
#import "app.h"

#include <string.h>

#define LOG_MODULE "upload"
#define LOG_ENABLE_DBG 0
#include "log.h"
#include "selection.h"
#include "session.h"
#include "terminal.h"

/* A piece of a file, and how many of them are on their way at most (see session-protocol.h) */
#define PIECE (64 * 1024)
#define AHEAD 4

@interface FootUpload : NSObject
@end

/* Those that aren't done (they're kept alive here) */
static NSMutableSet<FootUpload *> *uploads;

static void answered(uint64_t upload, bool done, const char *path, const char *error, void *data);

@implementation FootUpload {
    struct terminal *_term;     /* (Checked before it's used: it may be gone) */
    uint64_t _session;
    NSString *_host;

    NSArray<NSURL *> *_files;
    NSArray<NSURL *> *_temporary;   /* Those of them that are ours to remove */
    NSUInteger _index;
    NSMutableArray<NSString *> *_paths;

    /* The file that's being sent */
    NSFileHandle *_file;
    uint64_t _upload;
    unsigned _ahead;
    BOOL _all;
}

- (instancetype)initWithTerminal:(struct terminal *)term
                           files:(NSArray<NSURL *> *)files
                       temporary:(NSArray<NSURL *> *)temporary
{
    self = [super init];
    if (self == nil)
        return nil;

    _term = term;
    _session = session_link_id(term->session);
    _host = [NSString stringWithUTF8String:session_link_host(term->session)];
    _files = files;
    _temporary = temporary;
    _paths = [NSMutableArray array];
    return self;
}

/* The terminal, if it's still there (with its session) */
- (struct terminal *)terminal
{
    struct wayland *wayl = app_wayland();
    if (wayl == NULL)
        return NULL;

    tll_foreach(wayl->terms, it) {
        if (it->item == _term && _term->session != NULL && _term->window != NULL &&
            !_term->shutdown.in_progress && session_link_id(_term->session) == _session)
        {
            return _term;
        }
    }
    return NULL;
}

- (void)end
{
    if (_upload != 0)
        sessions_upload_cancel(_upload);
    _upload = 0;
    [_file closeFile];
    _file = nil;

    for (NSURL *url in _temporary)
        [NSFileManager.defaultManager removeItemAtURL:url error:NULL];
    [uploads removeObject:self];
}

- (void)failed:(NSString *)why
{
    NSString *name = _index < _files.count ? _files[_index].lastPathComponent : @"";
    struct terminal *term = [self terminal];
    LOG_WARN("%s: not copied to %s: %s", name.UTF8String, _host.UTF8String, why.UTF8String);

    if (term != NULL && term->window->nswindow != NULL) {
        NSAlert *alert = [[NSAlert alloc] init];
        alert.messageText = [NSString stringWithFormat:@"“%@” couldn’t be copied to %@.",
                             name, _host];
        alert.informativeText = why;
        [alert addButtonWithTitle:@"OK"];
        [alert beginSheetModalForWindow:(__bridge NSWindow *)term->window->nswindow
                      completionHandler:nil];
    }
    [self end];
}

/* More pieces of the file, as far as they may be sent ahead of their answers */
- (void)send
{
    while (!_all && _ahead < AHEAD) {
        NSData *piece = nil;
        @try {
            piece = [_file readDataOfLength:PIECE];
        } @catch (NSException *exception) {
            [self failed:@"It couldn’t be read."];
            return;
        }

        _all = piece.length < PIECE;
        if (!sessions_upload_send(_upload, piece.bytes, piece.length, _all)) {
            /* disconnect() inside send_msg() may already have invoked answered: -> failed: */
            if (_upload != 0) {
                _upload = 0;
                [self failed:@"The connection to it is lost."];
            }
            return;
        }
        _ahead++;
    }
}

/* The next file; or, after the last one: their paths there are pasted */
- (void)next
{
    struct terminal *term = [self terminal];
    if (term == NULL) {
        [self end];
        return;
    }

    if (_index == _files.count) {
        NSMutableString *list = [NSMutableString string];
        for (NSString *path in _paths)
            [list appendFormat:@"%@\r\n",
                  [NSURL fileURLWithPath:path isDirectory:NO].absoluteString];

        struct seat *seat = app_seat();
        const char *data = list.UTF8String;
        if (seat != NULL)
            selection_drop(seat, term, strdup(data), strlen(data), DATA_OFFER_MIME_URI_LIST);
        [self end];
        return;
    }

    NSURL *url = _files[_index];
    NSURL *resolved = [url URLByResolvingSymlinksInPath];
    NSNumber *regular = nil;
    [resolved getResourceValue:&regular forKey:NSURLIsRegularFileKey error:NULL];
    if (!regular.boolValue) {
        [self failed:@"Only files can be copied to another machine, not folders."];
        return;
    }

    _file = [NSFileHandle fileHandleForReadingFromURL:url error:NULL];
    if (_file == nil) {
        [self failed:@"It couldn’t be read."];
        return;
    }

    _all = NO;
    _ahead = 0;
    _upload = sessions_upload_begin(term->session, url.lastPathComponent.UTF8String,
                                    &answered, (__bridge void *)self);
    if (_upload == 0) {
        [self failed:@"The connection to it is lost."];
        return;
    }
    [self send];
}

- (void)answered:(uint64_t)upload done:(BOOL)done path:(const char *)path error:(const char *)error
{
    if (upload != _upload)
        return;

    if (error != NULL) {
        _upload = 0;
        NSString *why = [NSString stringWithUTF8String:error];
        if (why.length == 0)
            why = @"It failed";
        [self failed:[NSString stringWithFormat:@"%@%@.",
                      [why substringToIndex:1].uppercaseString, [why substringFromIndex:1]]];
        return;
    }

    if ([self terminal] == NULL) {
        [self end];
        return;
    }

    if (_ahead > 0)
        _ahead--;

    if (!done) {
        [self send];
        return;
    }

    _upload = 0;
    [_file closeFile];
    _file = nil;
    NSString *there = path != NULL ? [NSString stringWithUTF8String:path] : nil;
    if (there.length == 0) {
        [self failed:@"The remote path couldn’t be read."];
        return;
    }
    [_paths addObject:there];
    _index++;
    [self next];
}

@end

static void
answered(uint64_t upload, bool done, const char *path, const char *error, void *data)
{
    @autoreleasepool {
        [(__bridge FootUpload *)data answered:upload done:done path:path error:error];
    }
}

static bool
start(struct terminal *term, NSArray<NSURL *> *files, NSArray<NSURL *> *temporary)
{
    const char *host = term->session != NULL ? session_link_host(term->session) : NULL;
    if (host == NULL || host[0] == '\0' || files.count == 0 || !sessions_upload_supported())
        return false;

    if (uploads == nil)
        uploads = [NSMutableSet set];

    FootUpload *upload = [[FootUpload alloc] initWithTerminal:term files:files temporary:temporary];
    [uploads addObject:upload];
    [upload next];
    return true;
}

bool
upload_from(struct terminal *term, NSPasteboard *pb)
{
    const char *host = term->session != NULL ? session_link_host(term->session) : NULL;
    if (host == NULL || host[0] == '\0' || !sessions_upload_supported())
        return false;

    NSArray<NSURL *> *urls =
        [pb readObjectsForClasses:@[[NSURL class]]
                          options:@{NSPasteboardURLReadingFileURLsOnlyKey: @YES}];
    if (urls.count > 0)
        return start(term, urls, @[]);

    /* A picture, and no text (a screenshot): as a file of its own */
    if ([pb availableTypeFromArray:@[NSPasteboardTypeString]] != nil)
        return false;

    NSData *png = [pb dataForType:NSPasteboardTypePNG];
    if (png == nil) {
        NSData *tiff = [pb dataForType:NSPasteboardTypeTIFF];
        NSBitmapImageRep *image = tiff != nil ? [NSBitmapImageRep imageRepWithData:tiff] : nil;
        png = [image representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
    }
    if (png == nil)
        return false;

    NSDateFormatter *format = [[NSDateFormatter alloc] init];
    format.locale = [NSLocale localeWithLocaleIdentifier:@"en_US_POSIX"];
    format.dateFormat = @"yyyy-MM-dd-HHmmss";

    NSURL *folder = [[NSURL fileURLWithPath:NSTemporaryDirectory()]
        URLByAppendingPathComponent:NSUUID.UUID.UUIDString];
    NSURL *file = [folder URLByAppendingPathComponent:
        [NSString stringWithFormat:@"pasted-%@.png", [format stringFromDate:NSDate.date]]];
    if (![NSFileManager.defaultManager createDirectoryAtURL:folder
                                withIntermediateDirectories:YES
                                                 attributes:nil
                                                      error:NULL] ||
        ![png writeToURL:file atomically:NO])
    {
        [NSFileManager.defaultManager removeItemAtURL:folder error:NULL];
        return false;
    }

    if (!start(term, @[file], @[folder])) {
        [NSFileManager.defaultManager removeItemAtURL:folder error:NULL];
        return false;
    }
    return true;
}

bool
upload_paste(struct terminal *term)
{
    @autoreleasepool {
        return upload_from(term, NSPasteboard.generalPasteboard);
    }
}
