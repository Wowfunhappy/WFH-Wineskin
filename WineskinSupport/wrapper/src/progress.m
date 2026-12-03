/*
 * Shader Progress: the window of a wrapper's option "Compile cached shaders before startup".
 *
 * An application of its own (Contents/Helpers/Shader Progress.app in the wrapper), whose Info.plist makes
 * it an agent from the start (LSUIElement): a process of the wrapper's own bundle would be an application
 * of the Dock until it said otherwise, and the wrapper's Dock icon would come and go while its program
 * started. The launcher (StartShaderProgress() in main.m) starts it beside the program:
 *
 *     Shader Progress <the program's pid> <progress file> <wrapper> <title>
 *
 * wined3d (precompile_wait() in dlls/wined3d/shader_precompile.h) writes how far it is, "<done> <of>", to
 * the file about ten times a second and removes it at the end. The window, with the wrapper's icon,
 * "Compiling shaders..." and a progress bar, is there while the file is fresh, above a full-screen program
 * while an application of the wrapper is in front. It ends when the program and the wrapper's wineserver
 * are gone.
 */

#import <Cocoa/Cocoa.h>
#include <libproc.h>
#include <sys/stat.h>
#include <signal.h>

@interface Progress : NSObject
@property (strong) NSString *path, *wrapper, *title;
@property (strong) NSWindow *window;
@property (strong) NSProgressIndicator *bar;
@property (assign) pid_t app;
@property (assign) int ticks;
@end

@implementation Progress

- (void)makeWindow
{
    NSString *iconFile = [[NSBundle bundleWithPath:self.wrapper] objectForInfoDictionaryKey:@"CFBundleIconFile"];

    self.window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 400, 84) styleMask:NSTitledWindowMask
                                                backing:NSBackingStoreBuffered defer:NO];
    self.window.title = self.title;
    self.window.releasedWhenClosed = NO;
    self.window.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorFullScreenAuxiliary;

    /* the icon file itself: IconServices draws these icons wrongly at 48 pixels */
    if (iconFile.length && !iconFile.pathExtension.length) iconFile = [iconFile stringByAppendingPathExtension:@"icns"];
    NSImageView *icon = [[NSImageView alloc] initWithFrame:NSMakeRect(20, 18, 48, 48)];
    icon.image = [[NSImage alloc] initWithContentsOfFile:
                  [[self.wrapper stringByAppendingPathComponent:@"Contents/Resources"] stringByAppendingPathComponent:iconFile ?: @""]];
    icon.imageScaling = NSImageScaleProportionallyUpOrDown;
    [self.window.contentView addSubview:icon];

    NSTextField *label = [[NSTextField alloc] initWithFrame:NSMakeRect(82, 44, 298, 20)];
    label.stringValue = @"Compiling shaders...";
    label.editable = label.selectable = label.bezeled = label.drawsBackground = NO;
    [self.window.contentView addSubview:label];

    self.bar = [[NSProgressIndicator alloc] initWithFrame:NSMakeRect(84, 20, 296, 20)];
    self.bar.indeterminate = NO;
    self.bar.minValue = 0.0;
    self.bar.maxValue = 1.0;
    [self.window.contentView addSubview:self.bar];
    [self.window center];
}

/* Whether the application in front is one of the wrapper. */
- (BOOL)wrapperInFront
{
    NSString *front = [[NSWorkspace sharedWorkspace] frontmostApplication].executableURL.path;
    return [front hasPrefix:[self.wrapper stringByAppendingString:@"/"]];
}

/* Whether the wrapper's wineserver runs. */
- (BOOL)serverRunning
{
    NSString *server = [self.wrapper stringByAppendingPathComponent:@"Contents/Resources/Engine/bin/wineserver"];
    char path[PROC_PIDPATHINFO_MAXSIZE];
    int count = proc_listpids(PROC_ALL_PIDS, 0, NULL, 0) / sizeof(pid_t) + 64;
    pid_t *pids = calloc(count, sizeof(pid_t));
    BOOL ret = NO;

    count = pids ? proc_listpids(PROC_ALL_PIDS, 0, pids, count * sizeof(pid_t)) / sizeof(pid_t) : 0;
    for (int i = 0; i < count && !ret; i++)
        ret = pids[i] > 0 && proc_pidpath(pids[i], path, sizeof(path)) > 0 &&
              [[@(path) stringByStandardizingPath] isEqual:[server stringByStandardizingPath]];
    free(pids);
    return ret;
}

- (void)tick:(NSTimer *)timer
{
    unsigned int done = 0, total = 0;
    struct stat st;
    FILE *file = fopen(self.path.fileSystemRepresentation, "r");
    BOOL fresh = NO;

    if (file)
    {
        fresh = fscanf(file, "%u %u", &done, &total) == 2 && total && !fstat(fileno(file), &st) && time(NULL) - st.st_mtime < 4;
        fclose(file);
    }
    if (fresh)
    {
        if (!self.window) [self makeWindow];
        self.bar.doubleValue = MIN(1.0, (double)done / total);
        self.window.level = [self wrapperInFront] ? CGShieldingWindowLevel() + 2 : NSNormalWindowLevel;
        if (!self.window.isVisible) [self.window orderFrontRegardless];
    }
    else if (self.window.isVisible) [self.window orderOut:nil];

    if (++self.ticks % 20 || !kill(self.app, 0) || [self serverRunning]) return;
    unlink(self.path.fileSystemRepresentation);
    exit(0);
}

@end

int main(int argc, const char *argv[])
{
    @autoreleasepool {
        Progress *progress = [[Progress alloc] init];

        if (argc != 5) return 1;
        progress.app = atoi(argv[1]);
        progress.path = @(argv[2]);
        progress.wrapper = @(argv[3]);
        progress.title = @(argv[4]);
        [NSApplication sharedApplication];
        [NSTimer scheduledTimerWithTimeInterval:0.1 target:progress selector:@selector(tick:) userInfo:nil repeats:YES];
        [NSApp run];
    }
    return 0;
}
