/*
 * WFH Wineskin launcher.
 *
 * One app bundle is the whole wrapper:
 *   Contents/MacOS/Wineskin                 this launcher
 *   Contents/Resources/Engine/              the Wine installation (bin/wine runs 32- and 64-bit programs)
 *   Contents/SharedSupport/                 the Windows environment (WINEPREFIX): drive_c, dosdevices and the
 *                                           registry files; the build makes it, and a wrapper without one makes
 *                                           it on first use
 *   Contents/SharedSupport/Wineskin.plist   the program to run and the wrapper's options
 *   Contents/SharedSupport/Logs/            the output of the last run
 *
 * A configured wrapper runs its program in this process: before AppKit starts, the launcher execs Wine.
 * Every Wine process carries CFProcessPath, naming this launcher, from which CoreFoundation finds its main
 * bundle: the program is this app to the system -- one Dock icon, Keep in Dock and Recent Items. With no
 * program configured, or with Command held at launch, the launcher shows the configuration window instead.
 *
 * A wrapper is named by its bundle's file name: a copy renamed "Prince of Persia.app" is the application
 * "Prince of Persia", with an identifier of its own, so the system never confuses one wrapper for another.
 */

#import <Cocoa/Cocoa.h>
#import "profiles.h"
#import "shortcuts.h"
#include "../../../dlls/wined3d/wineskin_apis.h"
#include <CommonCrypto/CommonDigest.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/event.h>
#include <libproc.h>
#include <signal.h>
#include <unistd.h>

/* What the wrapper opens: a program's path, relative to the prefix, or a link that a program of the wrapper opens, as a
   store's shortcut for a game is ("steam://rungameid/1"). Chosen by a shortcut, it comes with the shortcut's name,
   the folder the program starts in when that isn't its own, and the shortcut's icon file. */
static NSString *const kProgramKey = @"Program";
static NSString *const kProgramNameKey = @"ProgramName";
static NSString *const kDirectoryKey = @"WorkingDirectory";
static NSString *const kProgramIconKey = @"ProgramIcon";
static NSString *const kArgumentsKey = @"Arguments";
static NSString *const kDebugLogKey = @"DebugLog";
static NSString *const kOptionAsAltKey = @"OptionAsAlt";
/* Whether the prefix is set up for a Retina display (see ApplyDisplayScale()). */
static NSString *const kRetinaModeKey = @"RetinaMode";
/* On unless set off: the Command keys act as Control, as a Mac user's shortcuts expect (Command-C copies,
   Command-S saves), and the app menu has the Mac's own Command-H and Command-Q. */
static NSString *const kCommandAsControlKey = @"CommandAsControl";

static BOOL CommandAsControl(NSDictionary *config)
{
    return config[kCommandAsControlKey] ? [config[kCommandAsControlKey] boolValue] : YES;
}
static NSString *const kWineDebugKey = @"WineDebug";
/* The graphics interfaces the wrapper offers its program, each with a switch: Direct3D 10, 11 and 12, and
   Vulkan (Direct3D 9 and older are always offered). A program that can draw with several picks the one it
   likes best of those it finds, which is not always the one that runs best here. A switch that is not stored
   has the value of ../../../dlls/wined3d/wineskin_apis.h, as in the engine. See ApplyRegistryOptions(). */
static NSString *const kDirectX10Key = @"DirectX10";
static NSString *const kDirectX11Key = @"DirectX11";
static NSString *const kDirectX12Key = @"DirectX12";
static NSString *const kVulkanKey = @"Vulkan";

/* The title of the switches' row in the configuration window. */
static NSString *const kGraphicsAPIsLabel = @"Available Graphics APIs:";

static NSArray *GraphicsAPIKeys(void)
{
    return @[ kDirectX10Key, kDirectX11Key, kDirectX12Key, kVulkanKey ];
}

static BOOL GraphicsAPIEnabled(NSDictionary *config, NSString *key)
{
    if (config[key]) return [config[key] boolValue];
    if ([key isEqualToString:kDirectX10Key]) return WINESKIN_API_DEFAULT_DIRECTX10;
    if ([key isEqualToString:kDirectX11Key]) return WINESKIN_API_DEFAULT_DIRECTX11;
    if ([key isEqualToString:kDirectX12Key]) return WINESKIN_API_DEFAULT_DIRECTX12;
    return WINESKIN_API_DEFAULT_VULKAN;
}

/* On unless set off: a fullscreen program's window goes full screen in a Space of its own, and its
   display mode changes are emulated, so the display keeps its own mode (winemac's FullScreenSpace and
   win32u's EmulateModeset). Off, the window covers the screen in the current Space and display mode
   changes are real. */
static NSString *const kFullScreenSpaceKey = @"FullScreenSpace";

static BOOL FullScreenSpace(NSDictionary *config)
{
    return config[kFullScreenSpaceKey] ? [config[kFullScreenSpaceKey] boolValue] : YES;
}

/* On unless set off: semaphores, events and mutexes live in memory the wineserver shares with the
   prefix's processes (msync), so releasing one or an uncontended wait makes no server round trip. The
   wineserver decides when it starts (WINEMSYNC=0 turns it off). */
static NSString *const kMsyncKey = @"Msync";

static BOOL Msync(NSDictionary *config)
{
    return config[kMsyncKey] ? [config[kMsyncKey] boolValue] : YES;
}

/* The Windows user of a wrapper is "Wineskin", whoever runs it on whichever Mac, and that user's
   folder (C:\users\Wineskin) is the wrapper's own folder in ~/Library/Application Support, named by
   kDataFolderKey: what a program saves for its user outlasts the wrapper, and the wrapper holds
   nothing of the person who runs it. In that folder, Documents is the Mac's Documents unless
   kDocumentsInSupportKey is on, and Downloads, Music, Pictures and Videos are the Mac's; AppData\Local\Temp
   is in the Mac's own temporary folder (TempFolderRedirect()). There are no links: Wine looks each of
   those folders up where WINESKIN_FOLDERS says ("folders that are other Unix folders" in
   dlls/ntdll/unix/file.c; FolderRedirects()). Application Support is laid over the user's folder in the
   prefix, which has the empty folders Windows programs expect, so that it only gets the folders a
   program puts something into. See ApplyProfile().

   A prefix made before the user was "Wineskin" has a user folder under the name of whoever made
   it. MigrateUser() moves it over once, and kProfileAliasKey keeps the old name, which Wine goes on
   looking up in the same place for the paths programs stored. */
static NSString *const kProfileAliasKey = @"ProfileAlias";
static NSString *const kWindowsUser = @"Wineskin";
static NSString *const kDocumentsInSupportKey = @"DocumentsInApplicationSupport";
static NSString *const kDataFolderKey = @"DataFolder";
/* Whether the prefix's text smoothing is set to ClearType (subpixel), as last matched to the Mac's. */
static NSString *const kLCDFontSmoothingKey = @"LCDFontSmoothing";
/* The program (as stored in kProgramKey) the bundle's icon was last made from. */
static NSString *const kIconProgramKey = @"IconProgram";
/* The bundle's path when its identifier was last set (IdentifierForWrapper()). */
static NSString *const kIdentifierPathKey = @"IdentifierPath";

@class Wrapper;
static NSString *DataFolderPath(Wrapper *w);
static NSString *FolderRedirects(Wrapper *w, BOOL ready);
static NSString *CacheFolderPath(Wrapper *w);
static NSString *UserRegistryPath(Wrapper *w);
/* While the build makes a wrapper's prefix, the Windows user's folder stays in it: nothing of the person
   who builds it is in the prefix, and nothing of the prefix in that person's Application Support. */
static BOOL keepUserFolderInPrefix;

static NSString *const kBundleIdentifierBase = @"com.wowfunhappy.wfhwineskin";
static NSString *const kConfigureArgument = @"--configure";

#pragma mark - Wrapper identity

/* A wrapper's bundle identifier comes from its program, so no two wrappers share one and Launch
   Services never opens one wrapper for another: the program's file name, then a hash of its path in
   the prefix, which tells apart programs with the same name (launcher.exe, setup.exe). A wrapper with
   no program has no identifier. Two wrappers of the same program (a copy of a wrapper) are told apart
   by IdentifierForWrapper(). */
static NSString *IdentifierForProgram(NSString *storedProgram)
{
    if (!storedProgram.length) return nil;

    NSCharacterSet *allowed = [NSCharacterSet characterSetWithCharactersInString:
        @"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-"];
    NSString *name = [[storedProgram lastPathComponent] stringByDeletingPathExtension];
    NSMutableString *component = [NSMutableString string];
    for (NSUInteger i = 0; i < name.length; i++) {
        unichar c = [name characterAtIndex:i];
        [component appendString:[allowed characterIsMember:c] ? [NSString stringWithCharacters:&c length:1] : @"-"];
    }

    /* FNV-1a of the path, case-insensitive as Windows paths are */
    const char *path = [storedProgram lowercaseString].UTF8String;
    uint32_t hash = 2166136261u;
    for (; *path; path++) hash = (hash ^ (uint8_t)*path) * 16777619u;

    return [NSString stringWithFormat:@"%@.%@-%08x", kBundleIdentifierBase, component, hash];
}

/* The identifier for this wrapper: its program's (IdentifierForProgram()), or that identifier with a hash
   of this bundle's path after it for a copy of a wrapper, which would otherwise share the original's and
   be opened for it, or the original for it. A copy is a wrapper whose settings name another path (they
   came with it), where a wrapper with the same identifier still is; a wrapper that was moved has none
   there. An identifier made so is kept while the program stays the same. */
static NSString *IdentifierForWrapper(NSDictionary *config, NSString *current, NSURL *bundleURL)
{
    NSString *identifier = IdentifierForProgram(config[kProgramKey]);
    NSString *path = [[bundleURL path] stringByStandardizingPath], *recorded = config[kIdentifierPathKey];

    if (!identifier) return nil;
    if ([current hasPrefix:[identifier stringByAppendingString:@"-"]]) return current;
    if (recorded.length && ![recorded isEqualToString:path])
    {
        NSString *plist = [recorded stringByAppendingPathComponent:@"Contents/Info.plist"];
        NSString *other = [NSDictionary dictionaryWithContentsOfFile:plist][@"CFBundleIdentifier"];

        if ([other isEqualToString:current.length ? current : identifier])
        {
            const char *p = [path lowercaseString].UTF8String;
            uint32_t hash = 2166136261u;
            for (; *p; p++) hash = (hash ^ (uint8_t)*p) * 16777619u;
            return [identifier stringByAppendingFormat:@"-%08x", hash];
        }
    }
    return identifier;
}

typedef enum { IdentityUnchanged, IdentityNameChanged, IdentityIdentifierChanged } IdentityChange;

/* Gives the bundle the name its file name calls for and the identifier its program calls for, and
   says what changed: this launch was registered under the old identity. */
static IdentityChange UpdateIdentity(NSMutableDictionary *config, BOOL *configChanged)
{
    NSURL *bundleURL = [[NSBundle mainBundle] bundleURL];
    NSString *name = [[bundleURL lastPathComponent] stringByDeletingPathExtension];
    NSString *plistPath = [[bundleURL path] stringByAppendingPathComponent:@"Contents/Info.plist"];
    NSMutableDictionary *info = [NSMutableDictionary dictionaryWithContentsOfFile:plistPath];
    *configChanged = NO;
    if (!info) return IdentityUnchanged;
    NSString *identifier = IdentifierForWrapper(config, info[@"CFBundleIdentifier"], bundleURL);
    NSString *path = [[bundleURL path] stringByStandardizingPath];

    /* a wrapper with no program (the blank one) has nothing to record */
    if (identifier && ![config[kIdentifierPathKey] isEqualToString:path])
    {
        config[kIdentifierPathKey] = path;
        *configChanged = YES;
    }
    BOOL sameIdentifier = identifier ? [info[@"CFBundleIdentifier"] isEqualToString:identifier] : !info[@"CFBundleIdentifier"];
    if (sameIdentifier && [info[@"CFBundleName"] isEqualToString:name]) return IdentityUnchanged;
    info[@"CFBundleName"] = name;
    if (identifier) info[@"CFBundleIdentifier"] = identifier;
    else [info removeObjectForKey:@"CFBundleIdentifier"];
    if (![info writeToFile:plistPath atomically:YES])
        return IdentityUnchanged;
    LSRegisterURL((__bridge CFURLRef)bundleURL, true);
    return sameIdentifier ? IdentityNameChanged : IdentityIdentifierChanged;
}

/* Opens this wrapper again through Launch Services, as a new instance. */
static BOOL Relaunch(BOOL configure)
{
    NSDictionary *configuration = @{ NSWorkspaceLaunchConfigurationArguments: configure ? @[ kConfigureArgument ] : @[] };
    return [[NSWorkspace sharedWorkspace] launchApplicationAtURL:[[NSBundle mainBundle] bundleURL]
                                                         options:NSWorkspaceLaunchNewInstance
                                                   configuration:configuration error:NULL] != nil;
}

/* When the identifier turns out to be another at a launch, asks the user to open the wrapper again, under the identity Launch
   Services now has for it, and quits. */
static void AskToOpenAgain(void)
{
    NSString *name = [[[[NSBundle mainBundle] bundleURL] lastPathComponent] stringByDeletingPathExtension];
    NSAlert *alert = [[NSAlert alloc] init];

    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
    [NSApp activateIgnoringOtherApps:YES];
    alert.messageText = [NSString stringWithFormat:@"%@ was updated. Please open it again.", name];
    [alert runModal];
    exit(0);
}

/* Tells the user why the wrapper's program did not start; a launch never fails without a word. */
static void ShowLaunchFailure(NSString *message, NSString *information)
{
    NSAlert *alert = [[NSAlert alloc] init];

    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
    [NSApp activateIgnoringOtherApps:YES];
    alert.messageText = message;
    alert.informativeText = [information stringByAppendingString:
        @"\n\nHold ⌘ while opening this app to change its settings."];
    [alert runModal];
}

#pragma mark - Wrapper paths and configuration

@interface Wrapper : NSObject
- (NSString *)binPath;
@property (readonly) NSString *bundlePath;
@property (readonly) NSString *enginePath;
@property (readonly) NSString *prefixPath;
@property (readonly) NSString *configPath;
@property (readonly) NSString *logsPath;
@property (readonly) NSMutableDictionary *config;
- (NSString *)name;
- (NSString *)wineBinary;
- (NSString *)wineserverBinary;
- (NSDictionary *)environment;
- (BOOL)prefixExists;
- (BOOL)usesWineskinUser;
- (BOOL)hasOtherUserFolder;
- (void)save;
- (NSString *)programUnixPath;
- (NSString *)programLink;
- (NSString *)unixPathForStoredPath:(NSString *)stored;
- (BOOL)canRun;
- (NSString *)storedPathForUnixPath:(NSString *)path;
- (NSString *)driveCPath;
/* An installer runs (Install Software…): the Windows user's folder is the
   prefix's, without Application Support, so that what it puts there is part of the wrapper. */
@property (assign) BOOL installing;
/* Whether a program is being run as the wrapper's own does, its settings the person's (StartWine()). */
@property (assign) BOOL runningProgram;
@end

/* The Zstandard decoder (zstddeclib.c, compiled with this file). */
size_t ZSTD_decompress(void *dst, size_t dst_capacity, const void *src, size_t src_size);
unsigned ZSTD_isError(size_t code);

/* The engine's Mac libraries (the .dylib files in lib and lib/gstreamer-1.0) are stored compressed in a wrapper, as
   "packed files" (WineskinSupport/scripts/pack-engine.py: a 96-byte header, then a Zstandard frame):
   dyld can't read them. Before Wine starts, they are unpacked into a folder that all wrappers with the
   same libraries share, ~/Library/Caches/Wineskin/Libraries/<hash of their names and contents>, and
   DYLD_FALLBACK_LIBRARY_PATH and WINESKIN_GST_PLUGIN_PATH (winegstreamer's plugin folder) name it. A file missing there, or of the wrong
   size, is unpacked again; every file's access time is set, so that the cache's pruning (prune_unpacked_files()
   in server/main.c) leaves what a running wrapper may still load. Returns nil when the engine's libraries
   are not packed or can't be unpacked. */
static const char kPackedMagic[24] = "Wineskin packed file 2\n";

static NSString *UnpackedLibraries(NSString *lib)
{
    NSFileManager *fm = [NSFileManager defaultManager];
    NSMutableArray *names = [NSMutableArray array];
    NSMutableDictionary *sizes = [NSMutableDictionary dictionary];
    NSMutableData *key = [NSMutableData data];
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    BOOL packed = NO;

    for (NSString *dir in @[ @"", @"gstreamer-1.0" ])
    {
        NSString *path = [lib stringByAppendingPathComponent:dir];
        for (NSString *name in [[fm contentsOfDirectoryAtPath:path error:NULL] sortedArrayUsingSelector:@selector(compare:)])
        {
            NSString *rel = dir.length ? [dir stringByAppendingPathComponent:name] : name;
            NSFileHandle *file;
            NSData *header;
            BOOL isDir;

            if (![name hasSuffix:@".dylib"] && ![name hasSuffix:@".so"]) continue;
            if (![fm fileExistsAtPath:[lib stringByAppendingPathComponent:rel] isDirectory:&isDir] || isDir) continue;
            file = [NSFileHandle fileHandleForReadingAtPath:[lib stringByAppendingPathComponent:rel]];
            header = [file readDataOfLength:96];
            [file closeFile];
            [names addObject:rel];
            [key appendData:[rel dataUsingEncoding:NSUTF8StringEncoding]];
            if (header.length == 96 && !memcmp(header.bytes, kPackedMagic, sizeof(kPackedMagic)))
            {
                unsigned long long size;

                packed = YES;
                [key appendData:[header subdataWithRange:NSMakeRange(24, 40)]];
                memcpy(&size, (const char *)header.bytes + 24, sizeof(size));
                sizes[rel] = @(size);
            }
            else
            {
                NSDictionary *attributes = [fm attributesOfItemAtPath:[lib stringByAppendingPathComponent:rel] error:NULL];

                [key appendData:[attributes.fileModificationDate.description dataUsingEncoding:NSUTF8StringEncoding]];
                sizes[rel] = @(attributes.fileSize);
            }
        }
    }
    if (!packed) return nil;

    CC_SHA256(key.bytes, (CC_LONG)key.length, digest);
    NSMutableString *hex = [NSMutableString string];
    for (int i = 0; i < 8; i++) [hex appendFormat:@"%02x", digest[i]];
    NSString *dest = [[NSHomeDirectory() stringByAppendingPathComponent:@"Library/Caches/Wineskin/Libraries"]
                      stringByAppendingPathComponent:hex];
    [fm createDirectoryAtPath:[dest stringByAppendingPathComponent:@"gstreamer-1.0"]
  withIntermediateDirectories:YES attributes:nil error:NULL];

    for (NSString *rel in names) @autoreleasepool
    {
        NSString *src = [lib stringByAppendingPathComponent:rel], *dst = [dest stringByAppendingPathComponent:rel];
        unsigned long long size = [sizes[rel] unsignedLongLongValue];
        struct stat st;
        NSData *data;

        if (!stat(dst.fileSystemRepresentation, &st) && (unsigned long long)st.st_size == size)
        {
            utimes(dst.fileSystemRepresentation, NULL);
            continue;
        }
        if (!(data = [NSData dataWithContentsOfFile:src options:NSDataReadingMappedIfSafe error:NULL])) return nil;

        NSData *contents = data;
        if (data.length >= 96 && !memcmp(data.bytes, kPackedMagic, sizeof(kPackedMagic)))
        {
            static const unsigned char none[32];
            NSMutableData *out = [NSMutableData dataWithLength:(NSUInteger)size];
            unsigned char sum[CC_SHA256_DIGEST_LENGTH];
            size_t done;

            if (memcmp((const char *)data.bytes + 64, none, 32)) return nil; /* packed with a dictionary */
            done = ZSTD_decompress(out.mutableBytes, out.length, (const char *)data.bytes + 96, data.length - 96);
            if (ZSTD_isError(done) || done != size) return nil;
            CC_SHA256(out.bytes, (CC_LONG)out.length, sum);
            if (memcmp(sum, (const char *)data.bytes + 32, sizeof(sum))) return nil;
            contents = out;
        }
        NSString *tmp = [dst stringByAppendingFormat:@".%d", getpid()];
        /* The folder is made again here: the cache's pruning removes the folders it finds empty. */
        [fm createDirectoryAtPath:[dst stringByDeletingLastPathComponent] withIntermediateDirectories:YES
                       attributes:nil error:NULL];
        if (![contents writeToFile:tmp atomically:NO]) return nil;
        chmod(tmp.fileSystemRepresentation, 0755);
        if (rename(tmp.fileSystemRepresentation, dst.fileSystemRepresentation)) return nil;
    }
    return dest;
}

@implementation Wrapper

- (instancetype)init
{
    if ((self = [super init])) {
        NSBundle *bundle = [NSBundle mainBundle];
        _bundlePath = [bundle bundlePath];
        _enginePath = [[bundle resourcePath] stringByAppendingPathComponent:@"Engine"];
        NSString *support = [bundle sharedSupportPath];
        _prefixPath = support;
        _configPath = [support stringByAppendingPathComponent:@"Wineskin.plist"];
        _logsPath = [support stringByAppendingPathComponent:@"Logs"];
        _config = [NSMutableDictionary dictionaryWithContentsOfFile:_configPath] ?: [NSMutableDictionary dictionary];
    }
    return self;
}

- (NSString *)name
{
    return [[[NSFileManager defaultManager] displayNameAtPath:self.bundlePath] stringByDeletingPathExtension];
}

- (NSString *)binPath { return [self.enginePath stringByAppendingPathComponent:@"bin"]; }
- (NSString *)wineBinary { return [[self binPath] stringByAppendingPathComponent:@"wine"]; }
- (NSString *)wineserverBinary { return [[self binPath] stringByAppendingPathComponent:@"wineserver"]; }
- (NSString *)driveCPath { return [self.prefixPath stringByAppendingPathComponent:@"drive_c"]; }

/* A prefix whose creation was interrupted has its registry but not Windows' own files, and Wine can't start
   in it (not even wineboot: "could not load kernel32.dll"); it doesn't count, and createPrefix replaces it. */
- (BOOL)prefixExists
{
    NSFileManager *fm = [NSFileManager defaultManager];

    return [fm fileExistsAtPath:[self.prefixPath stringByAppendingPathComponent:@"system.reg"]] &&
           [fm fileExistsAtPath:[self.prefixPath stringByAppendingPathComponent:@"drive_c/windows/system32/kernel32.dll"]];
}

- (void)save
{
    [[NSFileManager defaultManager] createDirectoryAtPath:[self.configPath stringByDeletingLastPathComponent]
                              withIntermediateDirectories:YES attributes:nil error:NULL];
    [self.config writeToFile:self.configPath atomically:YES];
}

/* Programs inside the prefix are stored relative to it, so a copied or moved wrapper keeps working. */
- (NSString *)storedPathForUnixPath:(NSString *)path
{
    NSString *prefix = [[self.prefixPath stringByStandardizingPath] stringByAppendingString:@"/"];
    NSString *standard = [path stringByStandardizingPath];
    if ([standard hasPrefix:prefix]) return [standard substringFromIndex:prefix.length];
    return standard;
}

- (NSString *)unixPathForStoredPath:(NSString *)stored
{
    if (!stored.length) return nil;
    if ([stored isAbsolutePath]) return stored;
    return [self.prefixPath stringByAppendingPathComponent:stored];
}

/* The program the wrapper opens; nil when it opens a link. */
- (NSString *)programUnixPath
{
    return [self programLink] ? nil : [self unixPathForStoredPath:self.config[kProgramKey]];
}

/* The link the wrapper opens; nil when it opens a program. */
- (NSString *)programLink
{
    NSString *stored = self.config[kProgramKey];
    return stored.length && IsProgramLink(stored) ? stored : nil;
}

/* Whether there is something to open, and a Windows environment to open it in. */
- (BOOL)canRun
{
    NSString *program = [self programUnixPath];
    return [self prefixExists] && ([self programLink] || (program && [[NSFileManager defaultManager] fileExistsAtPath:program]));
}

/* Whether the prefix's Windows user is kWindowsUser: it has no user folder of another name. */
/* A folder with the old user name of a migrated wrapper (kProfileAliasKey) does not count: Wine reaches
   it through the alias, and MigrateUser() merges it again at the next start with no server running. */
- (BOOL)usesWineskinUser
{
    NSString *users = [[self driveCPath] stringByAppendingPathComponent:@"users"];
    NSString *alias = self.config[kProfileAliasKey];

    for (NSString *user in [[NSFileManager defaultManager] contentsOfDirectoryAtPath:users error:NULL])
        if (![user isEqual:@"Public"] && ![user isEqual:@"Default"] && ![user isEqual:kWindowsUser] &&
            ![user hasPrefix:@"."] && !(alias.length && [user isEqual:alias]))
            return NO;
    return YES;
}

/* Whether the C: drive has a user folder other than Wineskin's, Public and Default. */
- (BOOL)hasOtherUserFolder
{
    NSString *users = [[self driveCPath] stringByAppendingPathComponent:@"users"];

    for (NSString *user in [[NSFileManager defaultManager] contentsOfDirectoryAtPath:users error:NULL])
        if (![user isEqual:@"Public"] && ![user isEqual:@"Default"] && ![user isEqual:kWindowsUser] &&
            ![user hasPrefix:@"."])
            return YES;
    return NO;
}

- (NSDictionary *)environment
{
    NSMutableDictionary *env = [[[NSProcessInfo processInfo] environment] mutableCopy];
    NSString *lib = [self.enginePath stringByAppendingPathComponent:@"lib"];
    env[@"WINEPREFIX"] = self.prefixPath;
    /* Wine names the Windows user after USER, and looks its folders up where WINESKIN_FOLDERS says. */
    if ([self usesWineskinUser]) env[@"USER"] = kWindowsUser;
    [env removeObjectForKey:@"WINESKIN_FOLDERS"];
    NSString *folders = FolderRedirects(self, NO);
    if (folders.length) env[@"WINESKIN_FOLDERS"] = folders;
    [env removeObjectsForKeys:@[ @"WINESKIN_USER_REGISTRY", @"WINESKIN_WRAPPER_REGISTRY" ]];
    NSString *registry = UserRegistryPath(self);
    if (registry) env[@"WINESKIN_USER_REGISTRY"] = registry;
    [env removeObjectForKey:@"WINESKIN_CACHE_FOLDER"];
    if (!keepUserFolderInPrefix) env[@"WINESKIN_CACHE_FOLDER"] = CacheFolderPath(self);
    env[@"CFProcessPath"] = [[NSBundle mainBundle] executablePath];
    /* Every Wine process takes this bundle as its own. The process this one becomes (ExecProgram) is
       the bundle's application; winemac starts the others as agents, which become applications when
       they show a window. */
    env[@"WINESKIN_APP_PID"] = [NSString stringWithFormat:@"%d", getpid()];
    env[@"PATH"] = [NSString stringWithFormat:@"%@:/usr/bin:/bin:/usr/sbin:/sbin", [self binPath]];
    env[@"DYLD_FALLBACK_LIBRARY_PATH"] = [NSString stringWithFormat:@"%@:/usr/lib", lib];
    NSString *unpacked = UnpackedLibraries(lib);
    if (unpacked)
    {
        env[@"DYLD_FALLBACK_LIBRARY_PATH"] = [NSString stringWithFormat:@"%@:%@:/usr/lib", unpacked, lib];
        env[@"WINESKIN_GST_PLUGIN_PATH"] = [unpacked stringByAppendingPathComponent:@"gstreamer-1.0"];
    }
    /* The wrapper is offline-first: Mono ships in the engine, and Gecko is off, so Wine never offers to
       download either. winemenubuilder is off: a wrapper exports no menu entries or file associations
       to the Mac. */
    env[@"WINEDLLOVERRIDES"] = @"mshtml=;winemenubuilder.exe=d";
    /* A WINEDEBUG already in the environment (from a command line) is kept. */
    NSString *debug = self.config[kWineDebugKey];
    /* A WINEMSYNC already in the environment is kept too. */
    if (!env[@"WINEMSYNC"])
        env[@"WINEMSYNC"] = Msync(self.config) ? @"1" : @"0";
    if (!env[@"WINEDEBUG"])
    {
        if ([self.config[kDebugLogKey] boolValue])
            env[@"WINEDEBUG"] = debug.length ? debug : @"err+all,warn+module,fixme+all";
        else
            env[@"WINEDEBUG"] = @"-all";
    }
    [env removeObjectForKey:@"WINELOADERNOEXEC"];
    return env;
}

@end

#pragma mark - Running Wine

static NSString *LogFilePath(Wrapper *w, NSString *name)
{
    [[NSFileManager defaultManager] createDirectoryAtPath:w.logsPath withIntermediateDirectories:YES attributes:nil error:NULL];
    return [w.logsPath stringByAppendingPathComponent:[name stringByAppendingPathExtension:@"log"]];
}

static void ApplyDataFolders(Wrapper *w);
/* Launches a task; NO when its program can't be started (NSTask raises an exception for that: the engine is
   gone when the wrapper was moved or deleted while it ran). */
static BOOL LaunchTask(NSTask *task)
{
    @try { [task launch]; }
    @catch (NSException *exception)
    {
        NSLog(@"Could not start %@: %@", task.launchPath, exception.reason);
        return NO;
    }
    return YES;
}

static NSTask *StartWineWithEnvironment(Wrapper *w, NSArray *args, NSString *directory, NSString *logName,
                                        NSDictionary *environment)
{
    NSTask *task = [[NSTask alloc] init];
    task.launchPath = [w wineBinary];
    task.arguments = args;
    task.environment = environment;
    [[NSFileManager defaultManager] createDirectoryAtPath:w.prefixPath withIntermediateDirectories:YES attributes:nil error:NULL];
    task.currentDirectoryPath = directory ?: w.prefixPath;
    NSString *log = LogFilePath(w, logName);
    [[NSFileManager defaultManager] createFileAtPath:log contents:nil attributes:nil];
    NSFileHandle *fh = [NSFileHandle fileHandleForWritingAtPath:log];
    task.standardOutput = fh;
    task.standardError = fh;
    if (!LaunchTask(task)) return nil;
    return task;
}

/* Starts an installer or a tool for the wrapper, or has Wine set up its registry: what it sets there is the
   wrapper's (UserRegistryPath()), but for a program that runs as the wrapper's own does (Wrapper.runningProgram). The user folders are put in place first: the environment tells Wine where they
   are. */
static NSTask *StartWine(Wrapper *w, NSArray *args, NSString *directory, NSString *logName)
{
    if ([w prefixExists] && !keepUserFolderInPrefix) ApplyDataFolders(w);
    NSMutableDictionary *env = [[w environment] mutableCopy];
    if (!w.runningProgram) env[@"WINESKIN_WRAPPER_REGISTRY"] = @"1";
    return StartWineWithEnvironment(w, args, directory, logName, env);
}

static void WaitForWineserver(Wrapper *w)
{
    NSTask *task = [[NSTask alloc] init];
    task.launchPath = [w wineserverBinary];
    task.arguments = @[ @"-w" ];
    task.environment = [w environment];
    if (!LaunchTask(task)) return;
    [task waitUntilExit];
}

static void KillWine(Wrapper *w)
{
    NSTask *task = [[NSTask alloc] init];
    task.launchPath = [w wineserverBinary];
    task.arguments = @[ @"-k" ];
    task.environment = [w environment];
    if (!LaunchTask(task)) return;
    [task waitUntilExit];
}

/* Mac driver options live in the prefix's registry. In Retina mode, Windows has two pixels per point
   each way, so the system DPI (LogPixels) is 192, as on Windows scaled to 200%; it is set when Retina
   mode changes (setDPI), leaving a DPI chosen in Wine's configuration alone otherwise.

   The graphics interface switches (GraphicsAPIKeys()) are wined3d's values of the same names there (see
   wined3d_api_enabled()): an interface that is off makes no device on the graphics card, and the program
   draws with one that is left if it can. A switch the wrapper has not stored has no value there, and the
   engine's own default holds. */
static void ApplyRegistryOptions(Wrapper *w, BOOL setDPI)
{
    NSString *reg = [NSString stringWithFormat:
        @"REGEDIT4\n\n[HKEY_CURRENT_USER\\Software\\Wine\\Mac Driver]\n"
        @"\"LeftOptionIsAlt\"=\"%@\"\n\"RightOptionIsAlt\"=\"%@\"\n\"RetinaMode\"=\"%@\"\n"
        @"\"LeftCommandIsCtrl\"=\"%@\"\n\"RightCommandIsCtrl\"=\"%@\"\n"
        @"\"FullScreenSpace\"=\"%@\"\n\"EmulateModeset\"=\"%@\"\n",
        [w.config[kOptionAsAltKey] boolValue] ? @"y" : @"n",
        [w.config[kOptionAsAltKey] boolValue] ? @"y" : @"n",
        [w.config[kRetinaModeKey] boolValue] ? @"y" : @"n",
        CommandAsControl(w.config) ? @"y" : @"n",
        CommandAsControl(w.config) ? @"y" : @"n",
        FullScreenSpace(w.config) ? @"y" : @"n",
        FullScreenSpace(w.config) ? @"y" : @"n"];
    reg = [reg stringByAppendingString:@"\n[HKEY_CURRENT_USER\\Software\\Wine\\Direct3D]\n"];
    for (NSString *key in GraphicsAPIKeys())
        reg = [reg stringByAppendingFormat:@"\"%@\"=%@\n", key,
               !w.config[key] ? @"-" : [w.config[key] boolValue] ? @"\"y\"" : @"\"n\""];
    if (setDPI)
        reg = [reg stringByAppendingFormat:@"\n[HKEY_CURRENT_USER\\Control Panel\\Desktop]\n\"LogPixels\"=dword:%08x\n",
               [w.config[kRetinaModeKey] boolValue] ? 192 : 96];
    NSString *file = [NSTemporaryDirectory() stringByAppendingPathComponent:
                      [NSString stringWithFormat:@"wineskin-%d.reg", getpid()]];
    [reg writeToFile:file atomically:YES encoding:NSUTF8StringEncoding error:NULL];
    NSTask *task = StartWine(w, @[ @"regedit", @"/S", file ], nil, @"Registry");
    [task waitUntilExit];
    [[NSFileManager defaultManager] removeItemAtPath:file error:NULL];
}

/* A Retina display is to Windows a display scaled to 200%: the Mac driver's Retina mode gives Windows
   the display's real pixels, and at a system DPI of 192 a program that declares itself DPI-aware draws
   sharp at twice the size while Wine scales the windows of one that does not, as Windows does. The prefix
   is set up for the main display as it is when a program starts, like Windows, which takes its system
   DPI at sign-in; the registry is written only when that differs from how the prefix is set up. */
static BOOL MainDisplayIsRetina(void)
{
    NSScreen *screen = [NSScreen screens].firstObject;
    return screen && screen.backingScaleFactor > 1;
}

static void ApplyDisplayScale(Wrapper *w)
{
    BOOL retina = MainDisplayIsRetina();
    if (![w prefixExists] || (w.config[kRetinaModeKey] && [w.config[kRetinaModeKey] boolValue] == retina)) return;
    w.config[kRetinaModeKey] = @(retina);
    [w save];
    ApplyRegistryOptions(w, YES);
}

/* The command that starts Wine on a program, for the program's architecture. Started on a program
   of the other architecture, a loader runs it in a new process (through start.exe), which would leave
   this one, the wrapper's application, as an empty launcher; and the 64-bit loader on its own starts
   the 32-bit one. So a 64-bit program gets the 64-bit preloader and loader, told not to switch
   (WINELOADERNOEXEC, as Wine's loaders tell each other). */
static NSArray *LoaderCommand(Wrapper *w, BOOL is64Bit, NSMutableDictionary *env)
{
    if (is64Bit)
    {
        NSString *dir = [w.enginePath stringByAppendingPathComponent:@"lib/wine/x86_64-unix"];
        NSString *preloader = [dir stringByAppendingPathComponent:@"wine-preloader"];
        NSString *loader = [dir stringByAppendingPathComponent:@"wine"];
        if ([[NSFileManager defaultManager] isExecutableFileAtPath:preloader] &&
            [[NSFileManager defaultManager] isExecutableFileAtPath:loader])
        {
            env[@"WINELOADERNOEXEC"] = @"1";
            return @[ preloader, loader ];
        }
    }
    return @[ [w wineBinary] ];
}

static NSArray *LoaderCommandForProgram(Wrapper *w, NSString *program, NSMutableDictionary *env)
{
    NSFileHandle *fh = [NSFileHandle fileHandleForReadingAtPath:program];
    NSData *dos = [fh readDataOfLength:0x40];
    uint32_t pe = 0;
    uint16_t machine = 0;

    if (dos.length == 0x40)
    {
        [dos getBytes:&pe range:NSMakeRange(0x3c, 4)];
        [fh seekToFileOffset:OSSwapLittleToHostInt32(pe) + 4];
        NSData *header = [fh readDataOfLength:2];
        if (header.length == 2) [header getBytes:&machine length:2];
    }
    [fh closeFile];

    return LoaderCommand(w, OSSwapLittleToHostInt16(machine) == 0x8664 /* IMAGE_FILE_MACHINE_AMD64 */, env);
}

/* A command line's arguments: white space separates them, but not inside double quotes, which are no part of them. */
static NSArray *SplitArguments(NSString *string)
{
    NSMutableArray *arguments = [NSMutableArray array];
    NSMutableString *current = nil;
    BOOL quoted = NO;

    for (NSUInteger i = 0; i < string.length; i++)
    {
        unichar c = [string characterAtIndex:i];

        if (!quoted && [[NSCharacterSet whitespaceAndNewlineCharacterSet] characterIsMember:c])
        {
            if (current) [arguments addObject:current];
            current = nil;
            continue;
        }
        if (!current) current = [NSMutableString string];
        if (c == '"') quoted = !quoted;
        else [current appendFormat:@"%C", c];
    }
    if (current) [arguments addObject:current];
    return arguments;
}

/* Each user's Desktop folder is a directory in the prefix rather than Wine's link to the Mac's
   Desktop, so the shortcuts installers put there stay out of Finder. */
static void KeepDesktopInPrefix(Wrapper *w)
{
    NSFileManager *fm = [NSFileManager defaultManager];
    NSString *users = [[w driveCPath] stringByAppendingPathComponent:@"users"];

    for (NSString *user in [fm contentsOfDirectoryAtPath:users error:NULL])
    {
        NSString *desktop = [[users stringByAppendingPathComponent:user] stringByAppendingPathComponent:@"Desktop"];
        NSDictionary *attrs = [fm attributesOfItemAtPath:desktop error:NULL];

        if (![attrs[NSFileType] isEqual:NSFileTypeSymbolicLink]) continue;
        if ([fm removeItemAtPath:desktop error:NULL])
            [fm createDirectoryAtPath:desktop withIntermediateDirectories:NO attributes:nil error:NULL];
    }
}

/* The wrapper's folder in ~/Library/Application Support. It is named after the wrapper the first time
   it is needed and keeps that name, so a renamed wrapper keeps its data. */
static NSString *DataFolderPath(Wrapper *w)
{
    NSString *name = w.config[kDataFolderKey];
    NSArray *dirs = NSSearchPathForDirectoriesInDomains(NSApplicationSupportDirectory, NSUserDomainMask, YES);

    if (!name.length)
    {
        /* a wrapper that has no program yet has no name of its own to keep */
        if (![w.config[kProgramKey] length])
            return [dirs.firstObject stringByAppendingPathComponent:@"Wineskin"];
        name = [w name];
        w.config[kDataFolderKey] = name;
        [w save];
    }
    return [dirs.firstObject stringByAppendingPathComponent:name];
}

/* The file of what the wrapper's program changes in the registry of the Windows user (HKEY_CURRENT_USER), in the
   wrapper's folder in Application Support. It is laid over the prefix's user.reg ("HKEY_CURRENT_USER in two layers"
   in server/registry.c), which keeps what installers and the tools of the configuration window set, as
   WINESKIN_WRAPPER_REGISTRY tells Wine for those (StartWine()). nil for a wrapper with no program: all it
   has is the wrapper's. */
static NSString *UserRegistryPath(Wrapper *w)
{
    if (keepUserFolderInPrefix || ![w.config[kProgramKey] length]) return nil;
    return [DataFolderPath(w) stringByAppendingPathComponent:@"user.reg"];
}

/* The wrapper's folder in ~/Library/Caches, with the name of the one in Application Support. What is in
   it can be made again: wined3d keeps the program's shaders there (dlls/wined3d/shader_precompile.h). */
static NSString *CacheFolderPath(Wrapper *w)
{
    NSArray *dirs = NSSearchPathForDirectoriesInDomains(NSCachesDirectory, NSUserDomainMask, YES);

    return [dirs.firstObject stringByAppendingPathComponent:DataFolderPath(w).lastPathComponent];
}

/* The line of FolderRedirects() for a Windows user's AppData\Local\Temp: a folder of the wrapper's own in the Mac's
   temporary folder, which the system empties (at a restart, and of what nothing has read for three days). It is
   laid over the user's Temp folder in the prefix, since the system also removes a folder there that has nothing in
   it, with the program still running: Wine makes it again for the next file put into it. */
static NSString *TempFolderRedirect(Wrapper *w, NSString *user, NSString *place)
{
    char temp[PATH_MAX];
    size_t len = confstr(_CS_DARWIN_USER_TEMP_DIR, temp, sizeof(temp));

    if (!len || len > sizeof(temp)) return nil;
    return [NSString stringWithFormat:@"C:\\users\\%@\\AppData\\Local\\Temp|%@\t%@", user,
            [@(temp) stringByAppendingPathComponent:[NSString stringWithFormat:@"%@.%@", kBundleIdentifierBase,
                                                     DataFolderPath(w).lastPathComponent]], place];
}

static BOOL IsLink(NSString *path)
{
    NSDictionary *attrs = [[NSFileManager defaultManager] attributesOfItemAtPath:path error:NULL];
    return [attrs[NSFileType] isEqual:NSFileTypeSymbolicLink];
}

/* Moves the items of one folder into another. An item that is a directory in both is merged the same
   way; a link the other folder has a counterpart of goes; any other item the other folder already
   has stays where it is. */
static void MergeFolder(NSString *from, NSString *to)
{
    NSFileManager *fm = [NSFileManager defaultManager];

    for (NSString *item in [fm contentsOfDirectoryAtPath:from error:NULL])
    {
        NSString *src = [from stringByAppendingPathComponent:item], *dst = [to stringByAppendingPathComponent:item];
        NSDictionary *srcAttrs = [fm attributesOfItemAtPath:src error:NULL];
        NSDictionary *dstAttrs = [fm attributesOfItemAtPath:dst error:NULL];

        if (!dstAttrs)
            [fm moveItemAtPath:src toPath:dst error:NULL];
        else if ([srcAttrs[NSFileType] isEqual:NSFileTypeDirectory] && [dstAttrs[NSFileType] isEqual:NSFileTypeDirectory])
        {
            MergeFolder(src, dst);
            rmdir(src.fileSystemRepresentation);
        }
        else if ([srcAttrs[NSFileType] isEqual:NSFileTypeSymbolicLink])
            [fm removeItemAtPath:src error:NULL];
    }
}

/* Finder's own items, which any folder it shows can get: a folder with nothing else is empty. */
static BOOL IsFinderItem(NSString *name)
{
    return [name isEqual:@".DS_Store"] || [name isEqual:@".localized"];
}

static BOOL IsEmptyFolder(NSString *path)
{
    NSArray *items = [[NSFileManager defaultManager] contentsOfDirectoryAtPath:path error:NULL];

    if (!items) return NO;
    for (NSString *item in items) if (!IsFinderItem(item)) return NO;
    return YES;
}

/* Whether a folder holds nothing but Finder's files (IsFinderItem()) and folders that hold nothing else.
   A link is never followed: it counts as something held. */
static BOOL IsEmptyTree(NSString *path)
{
    NSFileManager *fm = [NSFileManager defaultManager];
    NSArray *items = [fm contentsOfDirectoryAtPath:path error:NULL];

    if (!items) return NO;
    for (NSString *item in items)
    {
        NSString *sub = [path stringByAppendingPathComponent:item];
        NSString *type = [fm attributesOfItemAtPath:sub error:NULL][NSFileType];

        if (IsFinderItem(item) && [type isEqual:NSFileTypeRegular]) continue;
        if (![type isEqual:NSFileTypeDirectory] || !IsEmptyTree(sub)) return NO;
    }
    return YES;
}

/* Removes a folder IsEmptyTree() accepts: its Finder files, then its folders, then itself. rmdir()
   leaves any folder that holds something. */
static void RemoveEmptyTree(NSString *path)
{
    NSFileManager *fm = [NSFileManager defaultManager];

    for (NSString *item in [fm contentsOfDirectoryAtPath:path error:NULL])
    {
        NSString *sub = [path stringByAppendingPathComponent:item];
        NSString *type = [fm attributesOfItemAtPath:sub error:NULL][NSFileType];

        if (IsFinderItem(item) && [type isEqual:NSFileTypeRegular]) [fm removeItemAtPath:sub error:NULL];
        else if ([type isEqual:NSFileTypeDirectory]) RemoveEmptyTree(sub);
    }
    rmdir(path.fileSystemRepresentation);
}

/* A name in a folder for an item whose own name is taken there: "name (Windows).ext", then
   "name (Windows 2).ext" and so on; a folder's name keeps no extension apart. */
static NSString *FreeName(NSString *folder, NSString *name, BOOL isFolder)
{
    NSFileManager *fm = [NSFileManager defaultManager];
    NSString *base = isFolder ? name : [name stringByDeletingPathExtension];
    NSString *extension = isFolder ? @"" : [name pathExtension];

    if (!base.length) base = name, extension = @"";
    for (int i = 1; ; i++)
    {
        NSString *free = [base stringByAppendingString:i == 1 ? @" (Windows)" : [NSString stringWithFormat:@" (Windows %d)", i]];
        if (extension.length) free = [free stringByAppendingPathExtension:extension];
        if (![fm attributesOfItemAtPath:[folder stringByAppendingPathComponent:free] error:NULL]) return free;
    }
}

/* Moves what one folder holds into another, keeping all of it: an item whose name the other folder
   has nothing of moves as it is, a folder that both have is merged the same way, and any other item
   moves under a free name (FreeName()). A folder that holds nothing (IsEmptyTree()), such as the
   empty Screenshots folder Wine makes in Pictures, goes instead of moving. Finder's items stay. Returns
   YES when nothing else is left. */
static BOOL MoveItemsInto(NSString *from, NSString *to)
{
    NSFileManager *fm = [NSFileManager defaultManager];
    BOOL emptied = YES;

    for (NSString *item in [fm contentsOfDirectoryAtPath:from error:NULL])
    {
        NSString *src = [from stringByAppendingPathComponent:item], *dst = [to stringByAppendingPathComponent:item];
        NSDictionary *srcAttrs = [fm attributesOfItemAtPath:src error:NULL];
        NSDictionary *dstAttrs = [fm attributesOfItemAtPath:dst error:NULL];
        BOOL isFolder = [srcAttrs[NSFileType] isEqual:NSFileTypeDirectory];

        if (IsFinderItem(item)) continue;
        if (isFolder && IsEmptyTree(src))
        {
            RemoveEmptyTree(src);
            if ([fm attributesOfItemAtPath:src error:NULL]) emptied = NO;
            continue;
        }
        if (isFolder && [dstAttrs[NSFileType] isEqual:NSFileTypeDirectory])
        {
            if (MoveItemsInto(src, dst))
            {
                for (NSString *finder in [fm contentsOfDirectoryAtPath:src error:NULL])
                    [fm removeItemAtPath:[src stringByAppendingPathComponent:finder] error:NULL];
                rmdir(src.fileSystemRepresentation);
            }
            if ([fm attributesOfItemAtPath:src error:NULL]) emptied = NO;
            continue;
        }
        if (dstAttrs) dst = [to stringByAppendingPathComponent:FreeName(to, item, isFolder)];
        if (![fm moveItemAtPath:src toPath:dst error:NULL])
        {
            NSLog(@"Could not move %@ to %@", src, dst);
            emptied = NO;
        }
    }
    return emptied;
}

/* Readies the place of a folder whose Windows path is to be the Mac folder "target" (FolderRedirects()):
   the place is to be an empty directory, which a listing of its parent shows. A link there goes
   (removing a link never touches what it names) when it names the target or nothing, or with anyLink
   whatever it names; a directory there gives what it holds to the target (MoveItemsInto()). With
   ready off nothing changes: only whether the place is so, or is missing, is told. NO when the folder
   is to stay the place itself: the target is no directory, the place holds what could not move, or is
   a file or a link of the person's own. */
static BOOL ReadyFolderRedirect(NSString *place, NSString *target, BOOL anyLink, BOOL ready)
{
    NSFileManager *fm = [NSFileManager defaultManager];
    NSDictionary *attrs = [fm attributesOfItemAtPath:place error:NULL];
    struct stat place_st, target_st;
    BOOL isDir;

    if (!target || ![fm fileExistsAtPath:target isDirectory:&isDir] || !isDir) return NO;
    if ([attrs[NSFileType] isEqual:NSFileTypeSymbolicLink])
    {
        BOOL dangling = stat(place.fileSystemRepresentation, &place_st) != 0;
        BOOL same = !dangling && !stat(target.fileSystemRepresentation, &target_st) &&
                    place_st.st_dev == target_st.st_dev && place_st.st_ino == target_st.st_ino;

        if (!anyLink && !dangling && !same) return NO;
        if (!ready) return YES;
        if (unlink(place.fileSystemRepresentation)) return NO;
        attrs = nil;
    }
    else if (attrs && ![attrs[NSFileType] isEqual:NSFileTypeDirectory]) return NO;
    else if (attrs && !stat(place.fileSystemRepresentation, &place_st) && !stat(target.fileSystemRepresentation, &target_st) &&
             place_st.st_dev == target_st.st_dev && place_st.st_ino == target_st.st_ino)
        return NO;  /* the place is the target itself */
    else if (attrs && !IsEmptyFolder(place))
    {
        if (!ready || !MoveItemsInto(place, target)) return NO;
    }
    if (!attrs && ready) [fm createDirectoryAtPath:place withIntermediateDirectories:NO attributes:nil error:NULL];
    return YES;
}

/* Makes the place of a folder a directory of its own: a link there goes. */
static void KeepFolder(NSString *place)
{
    if (IsLink(place)) unlink(place.fileSystemRepresentation);
    [[NSFileManager defaultManager] createDirectoryAtPath:place withIntermediateDirectories:NO attributes:nil error:NULL];
}

/* The folder of the Wineskin user in the prefix. */
static NSString *ProfilePlace(Wrapper *w)
{
    return [[[w driveCPath] stringByAppendingPathComponent:@"users"] stringByAppendingPathComponent:kWindowsUser];
}

static NSString *MacFolder(NSSearchPathDirectory directory)
{
    return NSSearchPathForDirectoriesInDomains(directory, NSUserDomainMask, YES).firstObject;
}

/* Readies a folder of the Wineskin user that is the Mac folder "target" (ReadyFolderRedirect()): what the
   wrapper's folder in Application Support has under its name goes to the target, and its place in the
   prefix is an empty directory. NO when the folder is to stay in Application Support. */
static BOOL ReadyProfileFolder(Wrapper *w, NSString *name, NSString *target, BOOL anyLink, BOOL ready)
{
    NSFileManager *fm = [NSFileManager defaultManager];
    NSString *old = [DataFolderPath(w) stringByAppendingPathComponent:name];
    BOOL isDir;

    if (!target || ![fm fileExistsAtPath:target isDirectory:&isDir] || !isDir) return NO;
    if ([fm attributesOfItemAtPath:old error:NULL])
    {
        if (!ReadyFolderRedirect(old, target, anyLink, ready)) return NO;
        if (ready && IsEmptyTree(old)) RemoveEmptyTree(old);
    }
    if (ready) KeepFolder([ProfilePlace(w) stringByAppendingPathComponent:name]);
    return YES;
}

/* The folders of a Windows user's folder "home" that are other folders (by their names in it), as
   FolderRedirects() gives them: AppData in Application Support; Documents the Mac's or in Application Support, as kDocumentsInSupportKey says; Downloads,
   Music, Pictures and Videos the Mac's. The Wineskin user's folder (profile) is the wrapper's folder in
   Application Support itself, laid over the one in the prefix; another user's is in the prefix. */
static NSDictionary *UserFolderRedirects(Wrapper *w, NSString *home, BOOL profile, BOOL ready)
{
    NSMutableDictionary *redirects = [NSMutableDictionary dictionary];
    NSString *data = DataFolderPath(w), *appData = nil, *documents = nil;
    NSDictionary *macFolders = @{ @"Downloads" : @(NSDownloadsDirectory), @"Music" : @(NSMusicDirectory),
                                  @"Pictures" : @(NSPicturesDirectory), @"Videos" : @(NSMoviesDirectory) };
    BOOL documentsInSupport = [w.config[kDocumentsInSupportKey] boolValue];
    BOOL (^readied)(NSString *, NSString *, BOOL) = ^BOOL(NSString *name, NSString *target, BOOL anyLink) {
        if (profile) return ReadyProfileFolder(w, name, target, anyLink, ready);
        return ReadyFolderRedirect([home stringByAppendingPathComponent:name], target, anyLink, ready);
    };

    if (!profile)
    {
        appData = [data stringByAppendingPathComponent:@"AppData"];
        if (ready)
            [[NSFileManager defaultManager] createDirectoryAtPath:appData withIntermediateDirectories:YES attributes:nil error:NULL];
        if (readied(@"AppData", appData, NO))
            redirects[@"AppData"] = appData;
    }

    if (!documentsInSupport) documents = MacFolder(NSDocumentDirectory);
    else if (!profile) documents = [data stringByAppendingPathComponent:@"Documents"];
    if (documents && ready && documentsInSupport)
        [[NSFileManager defaultManager] createDirectoryAtPath:documents withIntermediateDirectories:YES attributes:nil error:NULL];
    if (readied(@"Documents", documents, YES))
        redirects[@"Documents"] = documents;
    else if (ready && profile && documentsInSupport)
    {
        KeepFolder([ProfilePlace(w) stringByAppendingPathComponent:@"Documents"]);
        if (IsLink([data stringByAppendingPathComponent:@"Documents"]))
            unlink([data stringByAppendingPathComponent:@"Documents"].fileSystemRepresentation);
    }

    for (NSString *name in macFolders)
    {
        NSString *target = MacFolder([macFolders[name] unsignedIntegerValue]);
        if (readied(name, target, NO))
            redirects[name] = target;
    }
    return redirects;
}

/* The folders of the Windows file system that are other folders of the Mac, as Wine takes them from
   WINESKIN_FOLDERS ("folders that are other Unix folders" in dlls/ntdll/unix/file.c): a line for each,
   its Windows path, "|" and the Mac folder. For the Wineskin user they are the user's folder
   (C:\users\Wineskin, also under kProfileAliasKey's name), with a tab and its place in the prefix, which
   it is laid over, its folders of UserFolderRedirects() and its Temp folder (TempFolderRedirect()); for
   the users of a prefix that MigrateUser() could not bring over yet, their folders of
   UserFolderRedirects() and their Temp folder. With ready on, the places of the folders are readied first
   (ReadyFolderRedirect()). */
static NSString *FolderRedirects(Wrapper *w, BOOL ready)
{
    NSFileManager *fm = [NSFileManager defaultManager];
    NSString *users = [[w driveCPath] stringByAppendingPathComponent:@"users"];
    NSMutableArray *lines = [NSMutableArray array];

    if (keepUserFolderInPrefix) return @"";
    if ([w usesWineskinUser])
    {
        NSString *data = DataFolderPath(w), *alias = w.config[kProfileAliasKey];
        NSMutableArray *names = [NSMutableArray arrayWithObject:kWindowsUser];
        NSDictionary *folders = UserFolderRedirects(w, data, YES, ready);

        if (alias.length && ![alias isEqual:kWindowsUser]) [names addObject:alias];
        if (!w.installing)
            for (NSString *name in names)
                [lines addObject:[NSString stringWithFormat:@"C:\\users\\%@|%@\t%@", name, data, ProfilePlace(w)]];
        for (NSString *name in names)
        {
            NSString *temp = TempFolderRedirect(w, name, [ProfilePlace(w) stringByAppendingPathComponent:@"AppData/Local/Temp"]);

            for (NSString *folder in folders)
                [lines addObject:[NSString stringWithFormat:@"C:\\users\\%@\\%@|%@", name, folder, folders[folder]]];
            if (temp) [lines addObject:temp];
        }
    }
    else
    {
        for (NSString *user in [fm contentsOfDirectoryAtPath:users error:NULL])
        {
            NSString *home = [users stringByAppendingPathComponent:user];
            NSDictionary *folders;

            if ([user isEqual:@"Public"] || [user isEqual:@"Default"] || [user hasPrefix:@"."] || IsLink(home)) continue;
            folders = UserFolderRedirects(w, home, NO, ready);
            for (NSString *folder in folders)
                [lines addObject:[NSString stringWithFormat:@"C:\\users\\%@\\%@|%@", user, folder, folders[folder]]];
            NSString *temp = TempFolderRedirect(w, user, [folders[@"AppData"] ?: [home stringByAppendingPathComponent:@"AppData"]
                                                          stringByAppendingPathComponent:@"Local/Temp"]);
            if (temp) [lines addObject:temp];
        }
    }
    return [lines componentsJoinedByString:@"\n"];
}

/* Whether a Wine server is running for the prefix: its socket answers. */
static BOOL ServerIsRunning(Wrapper *w)
{
    struct stat st;
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    BOOL running = NO;
    int fd;

    if (stat(w.prefixPath.fileSystemRepresentation, &st)) return NO;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "/tmp/.wine-%u/server-%llx-%llx/socket",
             getuid(), (unsigned long long)st.st_dev, (unsigned long long)st.st_ino);
    if ((fd = socket(AF_UNIX, SOCK_STREAM, 0)) == -1) return NO;
    running = !connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    close(fd);
    return running;
}

/* Brings a prefix whose user has the name of whoever made it over to the "Wineskin" user, once, while
   no program of the wrapper runs: what the user's folder holds goes to the Application Support folder
   (what is there already stays), the saved registry names C:\users\Wineskin where it named the
   folder, and kProfileAliasKey keeps the old name for Wine to go on looking up. */
static void MigrateUser(Wrapper *w)
{
    NSFileManager *fm = [NSFileManager defaultManager];
    NSString *users = [[w driveCPath] stringByAppendingPathComponent:@"users"];
    NSString *data = DataFolderPath(w);

    if (ServerIsRunning(w)) return;
    [fm createDirectoryAtPath:data withIntermediateDirectories:YES attributes:nil error:NULL];
    for (NSString *user in [fm contentsOfDirectoryAtPath:users error:NULL])
    {
        NSString *home = [users stringByAppendingPathComponent:user];

        if ([user isEqual:@"Public"] || [user isEqual:@"Default"] || [user isEqual:kWindowsUser] || [user hasPrefix:@"."])
            continue;
        if (IsLink(home))
        {
            [fm removeItemAtPath:home error:NULL];
            continue;
        }
        for (NSString *item in [fm contentsOfDirectoryAtPath:home error:NULL])
        {
            NSString *path = [home stringByAppendingPathComponent:item];
            if (IsEmptyTree(path)) RemoveEmptyTree(path);
        }
        MergeFolder(home, data);
        if (rmdir(home.fileSystemRepresentation))
            [fm moveItemAtPath:home toPath:[users stringByAppendingPathComponent:
                                            [NSString stringWithFormat:@".%@ (not merged)", user]] error:NULL];
        if (![w.config[kProfileAliasKey] length])
            w.config[kProfileAliasKey] = user;

        /* the registry files spell a path with two backslashes for each separator */
        NSData *from = [[NSString stringWithFormat:@"C:\\\\users\\\\%@", user] dataUsingEncoding:NSASCIIStringEncoding];
        NSData *to = [[NSString stringWithFormat:@"C:\\\\users\\\\%@", kWindowsUser] dataUsingEncoding:NSASCIIStringEncoding];
        if (!from) continue;
        for (NSString *name in @[ @"system.reg", @"user.reg", @"userdef.reg" ])
        {
            NSString *path = [w.prefixPath stringByAppendingPathComponent:name];
            NSMutableData *file = [NSMutableData dataWithContentsOfFile:path];
            NSRange found, range = NSMakeRange(0, file.length);
            BOOL changed = NO;

            while (file && (found = [file rangeOfData:from options:0 range:range]).location != NSNotFound)
            {
                /* the whole folder name: a separator or the end of the value follows */
                const char *bytes = file.bytes;
                NSUInteger after = found.location + found.length;
                if (after >= file.length || bytes[after] == '\\' || bytes[after] == '"')
                {
                    [file replaceBytesInRange:found withBytes:to.bytes length:to.length];
                    after = found.location + to.length;
                    changed = YES;
                }
                range = NSMakeRange(after, file.length - after);
            }
            if (changed) [file writeToFile:path atomically:YES];
        }
    }
    [fm createDirectoryAtPath:[users stringByAppendingPathComponent:kWindowsUser]
  withIntermediateDirectories:YES attributes:nil error:NULL];
    rmdir(data.fileSystemRepresentation);  /* nothing was brought over */
    [w save];
}

/* The folders of a Windows user that programs expect, each after the one it is in. */
static NSString *const kUserFolders[] =
{
    @"AppData", @"AppData/Local", @"AppData/Local/Microsoft", @"AppData/Local/Microsoft/Windows",
    @"AppData/Local/Microsoft/Windows/History", @"AppData/Local/Microsoft/Windows/INetCache",
    @"AppData/Local/Microsoft/Windows/INetCookies", @"AppData/Local/Temp", @"AppData/LocalLow",
    @"AppData/Roaming", @"AppData/Roaming/Microsoft", @"AppData/Roaming/Microsoft/Windows",
    @"AppData/Roaming/Microsoft/Windows/AccountPictures", @"AppData/Roaming/Microsoft/Windows/Network Shortcuts",
    @"AppData/Roaming/Microsoft/Windows/Printer Shortcuts", @"AppData/Roaming/Microsoft/Windows/Recent",
    @"AppData/Roaming/Microsoft/Windows/SendTo", @"AppData/Roaming/Microsoft/Windows/Start Menu",
    @"AppData/Roaming/Microsoft/Windows/Start Menu/Programs",
    @"AppData/Roaming/Microsoft/Windows/Start Menu/Programs/Administrative Tools",
    @"AppData/Roaming/Microsoft/Windows/Start Menu/Programs/StartUp", @"AppData/Roaming/Microsoft/Windows/Templates",
    @"AppData/Roaming/Microsoft/Windows/Themes", @"Contacts", @"Desktop", @"Favorites", @"Links", @"Saved Games",
    @"Searches",
};

/* Readies the "Wineskin" user's folder for the person running the wrapper now. The wrapper's folder in
   Application Support is laid over users\Wineskin in the prefix ("folders that are other Unix folders" in
   dlls/ntdll/unix/file.c): the prefix's has the folders that Windows programs expect (kUserFolders) and what
   installers put there (Wrapper.installing), and Application Support gets what a program makes or changes. A link
   Wine made there, such as Desktop's, becomes a directory. Then the folders that are other folders are readied
   (FolderRedirects()). */
static void ApplyProfile(Wrapper *w)
{
    NSFileManager *fm = [NSFileManager defaultManager];
    NSString *profile = ProfilePlace(w);

    KeepFolder(profile);
    for (NSString *item in [fm contentsOfDirectoryAtPath:profile error:NULL])
    {
        NSString *src = [profile stringByAppendingPathComponent:item];

        /* a link that Wine made there names a Mac folder */
        if (IsLink(src)) [fm removeItemAtPath:src error:NULL];
    }
    for (size_t i = 0; i < sizeof(kUserFolders) / sizeof(*kUserFolders); i++)
        KeepFolder([profile stringByAppendingPathComponent:kUserFolders[i]]);
    FolderRedirects(w, YES);
}

/* Puts the user folders where the options say: ApplyProfile() for the Wineskin user, after
   MigrateUser() for a prefix with a user folder of another name. Such a prefix that could not be
   brought over now (a program of the wrapper is running) gets each user's folders readied where they
   are (FolderRedirects()). */
static void ApplyDataFolders(Wrapper *w)
{
    if ([w hasOtherUserFolder]) MigrateUser(w);
    if ([w usesWineskinUser])
    {
        ApplyProfile(w);
        return;
    }
    FolderRedirects(w, YES);
}

/* The first icon group of a Windows program, as the contents of a .ico file; nil when the file is not
   a PE image or has no icon. The first group in resource order is the one Windows shows for the file. */
static NSData *ProgramIconData(NSString *program)
{
    NSData *file = [NSData dataWithContentsOfFile:program options:NSDataReadingMappedIfSafe error:NULL];
    const uint8_t *b = file.bytes;
    NSUInteger len = file.length;

#define RD16(o) ((o) + 2 <= len ? (uint32_t)(b[o] | b[(o) + 1] << 8) : 0)
#define RD32(o) ((o) + 4 <= len ? (uint32_t)b[o] | (uint32_t)b[(o) + 1] << 8 | (uint32_t)b[(o) + 2] << 16 | (uint32_t)b[(o) + 3] << 24 : 0)

    if (len < 0x40 || RD16(0) != 0x5a4d) return nil;
    NSUInteger pe = RD32(0x3c);
    if (RD32(pe) != 0x4550) return nil;
    NSUInteger sectionCount = RD16(pe + 6), optional = pe + 24, sections = optional + RD16(pe + 20);
    uint32_t magic = RD16(optional);
    uint32_t resourceRVA = RD32(optional + (magic == 0x20b ? 112 : 96) + 2 * 8);
    if (!resourceRVA) return nil;

    /* file offset of an RVA, 0 when no section holds it */
    NSUInteger (^offsetOfRVA)(uint32_t) = ^NSUInteger(uint32_t rva) {
        for (NSUInteger i = 0; i < sectionCount; i++)
        {
            NSUInteger s = sections + i * 40;
            uint32_t va = RD32(s + 12), vsize = MAX(RD32(s + 8), RD32(s + 16));
            if (rva >= va && rva < va + vsize) return RD32(s + 20) + (rva - va);
        }
        return 0;
    };
    NSUInteger root = offsetOfRVA(resourceRVA);
    if (!root) return nil;

    /* The entry of a resource directory with the given id, or its first entry for id 0; returns the
       offset of the subdirectory or data entry it points to, 0 when there is none. */
    NSUInteger (^entry)(NSUInteger, uint32_t) = ^NSUInteger(NSUInteger dir, uint32_t wanted) {
        NSUInteger count = RD16(dir + 12) + RD16(dir + 14);
        for (NSUInteger i = 0; i < count; i++)
        {
            NSUInteger e = dir + 16 + i * 8;
            if (!wanted || RD32(e) == wanted) return root + (RD32(e + 4) & 0x7fffffff);
        }
        return 0;
    };
    /* the data of the resource of a type: the one with the given id, or the first for id 0 */
    NSData *(^resource)(uint32_t, uint32_t) = ^NSData *(uint32_t type, uint32_t wanted) {
        NSUInteger dir = entry(root, type);
        if (dir) dir = entry(dir, wanted);
        if (dir) dir = entry(dir, 0);
        if (!dir) return nil;
        NSUInteger offset = offsetOfRVA(RD32(dir)), size = RD32(dir + 4);
        if (!offset || !size || offset + size > len) return nil;
        return [file subdataWithRange:NSMakeRange(offset, size)];
    };

    NSData *group = resource(14 /* RT_GROUP_ICON */, 0);
    const uint8_t *g = group.bytes;
    if (group.length < 6) return nil;
    NSUInteger count = g[4] | g[5] << 8;
    if (!count || group.length < 6 + count * 14) return nil;

    NSMutableData *ico = [NSMutableData dataWithBytes:g length:6];
    NSMutableData *images = [NSMutableData data];
    NSMutableArray *kept = [NSMutableArray array];
    for (NSUInteger i = 0; i < count; i++)
    {
        const uint8_t *e = g + 6 + i * 14;
        NSData *image = resource(3 /* RT_ICON */, e[12] | e[13] << 8);
        if (image) [kept addObject:@[ [NSData dataWithBytes:e length:8], image ]];
    }
    if (!kept.count) return nil;
    uint16_t keptCount = OSSwapHostToLittleInt16(kept.count);
    [ico replaceBytesInRange:NSMakeRange(4, 2) withBytes:&keptCount];
    for (NSArray *k in kept)
    {
        uint32_t size = OSSwapHostToLittleInt32((uint32_t)[k[1] length]);
        uint32_t offset = OSSwapHostToLittleInt32((uint32_t)(6 + kept.count * 16 + images.length));
        [ico appendData:k[0]];
        [ico appendBytes:&size length:4];
        [ico appendBytes:&offset length:4];
        [images appendData:k[1]];
    }
    [ico appendData:images];
    return ico;
#undef RD16
#undef RD32
}

/* Writes an icon file's images as a .icns file with the sizes Finder and the Dock use, each drawn
   from the smallest image at least that large. ImageIO writes the 16-, 32- and 48-pixel images as
   is32, il32 and ih32 elements, which IconServices draws; it draws 64 pixels from the 128-pixel image. */
static BOOL WriteIcns(NSData *ico, NSString *path)
{
    NSArray *reps = [NSBitmapImageRep imageRepsWithData:ico];
    NSInteger largest = 0;

    for (NSImageRep *rep in reps) largest = MAX(largest, rep.pixelsWide);
    if (!largest) return NO;

    NSMutableArray *images = [NSMutableArray array];
    CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
    for (NSNumber *n in @[ @16, @32, @48, @128, @256, @512 ])
    {
        NSInteger size = n.integerValue;
        NSBitmapImageRep *best = nil;

        if (size > MAX(largest, 128)) continue;
        for (NSBitmapImageRep *rep in reps)
        {
            if (![rep isKindOfClass:[NSBitmapImageRep class]]) continue;
            BOOL enough = rep.pixelsWide >= size, bestEnough = best.pixelsWide >= size;
            if (!best || (enough && (!bestEnough || rep.pixelsWide < best.pixelsWide ||
                                     (rep.pixelsWide == best.pixelsWide && rep.bitsPerPixel > best.bitsPerPixel))) ||
                (!enough && !bestEnough && (rep.pixelsWide > best.pixelsWide ||
                                            (rep.pixelsWide == best.pixelsWide && rep.bitsPerPixel > best.bitsPerPixel))))
                best = rep;
        }
        CGContextRef ctx = CGBitmapContextCreate(NULL, size, size, 8, 0, space, (CGBitmapInfo)kCGImageAlphaPremultipliedLast);
        if (!ctx || !best.CGImage) { if (ctx) CGContextRelease(ctx); continue; }
        CGContextSetInterpolationQuality(ctx, kCGInterpolationHigh);
        CGContextDrawImage(ctx, CGRectMake(0, 0, size, size), best.CGImage);
        [images addObject:CFBridgingRelease(CGBitmapContextCreateImage(ctx))];
        CGContextRelease(ctx);
    }
    CGColorSpaceRelease(space);
    if (!images.count) return NO;

    CGImageDestinationRef dest = CGImageDestinationCreateWithURL((__bridge CFURLRef)[NSURL fileURLWithPath:path],
                                                                 CFSTR("com.apple.icns"), images.count, NULL);
    if (!dest) return NO;
    for (id image in images) CGImageDestinationAddImage(dest, (__bridge CGImageRef)image, NULL);
    BOOL ok = CGImageDestinationFinalize(dest);
    CFRelease(dest);
    return ok;
}

/* The bundle's icon is the program's own, so Finder shows what the Dock shows while it runs; a
   program without an icon leaves the blank wrapper's. Done when the program changes. */
static void MatchBundleIcon(Wrapper *w)
{
    NSString *stored = w.config[kProgramKey] ?: @"", *iconFile = [w unixPathForStoredPath:w.config[kProgramIconKey]];
    if ([w.config[kIconProgramKey] isEqual:stored]) return;

    NSFileManager *fm = [NSFileManager defaultManager];
    NSString *resources = [w.bundlePath stringByAppendingPathComponent:@"Contents/Resources"];
    NSString *icon = [resources stringByAppendingPathComponent:@"Wineskin.icns"];
    NSString *blank = [resources stringByAppendingPathComponent:@"Blank.icns"];
    NSString *temp = [NSTemporaryDirectory() stringByAppendingPathComponent:
                      [NSString stringWithFormat:@"wineskin-%d.icns", getpid()]];
    NSString *program = [w programUnixPath];
    NSData *ico = iconFile ? [NSData dataWithContentsOfFile:iconFile] : nil;
    if (!ico && program) ico = ProgramIconData(program);
    BOOL changed = NO;

    if (ico && WriteIcns(ico, temp))
        changed = [fm removeItemAtPath:icon error:NULL] && [fm copyItemAtPath:temp toPath:icon error:NULL];
    else if ([fm fileExistsAtPath:blank] && ![fm contentsEqualAtPath:blank andPath:icon])
        changed = [fm removeItemAtPath:icon error:NULL] && [fm copyItemAtPath:blank toPath:icon error:NULL];
    [fm removeItemAtPath:temp error:NULL];

    if (changed)
    {
        /* Finder and the Dock reread an application's icon when the bundle's modification date changes */
        [fm setAttributes:@{ NSFileModificationDate : [NSDate date] } ofItemAtPath:w.bundlePath error:NULL];
        [[NSWorkspace sharedWorkspace] noteFileSystemChanged:w.bundlePath];
    }
    w.config[kIconProgramKey] = stored;
    [w save];
}

/* Whether the Mac draws text with LCD (subpixel) smoothing: the default, and any AppleFontSmoothing
   level but 0, which "Use LCD font smoothing when available" off sets. */
static BOOL MacUsesLCDFontSmoothing(void)
{
    CFPropertyListRef value = CFPreferencesCopyAppValue(CFSTR("AppleFontSmoothing"), kCFPreferencesAnyApplication);
    int level = 2;

    if (value)
    {
        if (CFGetTypeID(value) == CFNumberGetTypeID()) CFNumberGetValue(value, kCFNumberIntType, &level);
        CFRelease(value);
    }
    return level != 0;
}

/* Windows text smoothing follows the Mac's: ClearType when the Mac uses LCD smoothing, standard
   (grayscale) otherwise. The registry is written only when the Mac's setting differs from the one
   last matched, so a launch normally costs nothing. */
static void MatchFontSmoothing(Wrapper *w)
{
    BOOL lcd = MacUsesLCDFontSmoothing();

    if (w.config[kLCDFontSmoothingKey] && [w.config[kLCDFontSmoothingKey] boolValue] == lcd) return;

    NSString *reg = [NSString stringWithFormat:
        @"REGEDIT4\n\n[HKEY_CURRENT_USER\\Control Panel\\Desktop]\n"
        @"\"FontSmoothing\"=\"2\"\n\"FontSmoothingType\"=dword:%08x\n\"FontSmoothingOrientation\"=dword:00000001\n",
        lcd ? 2 /* FE_FONTSMOOTHINGCLEARTYPE */ : 1 /* FE_FONTSMOOTHINGSTANDARD */];
    NSString *file = [NSTemporaryDirectory() stringByAppendingPathComponent:
                      [NSString stringWithFormat:@"wineskin-%d.reg", getpid()]];
    [reg writeToFile:file atomically:YES encoding:NSUTF8StringEncoding error:NULL];
    NSTask *task = StartWine(w, @[ @"regedit", @"/S", file ], nil, @"Registry");
    [task waitUntilExit];
    [[NSFileManager defaultManager] removeItemAtPath:file error:NULL];
    if (task.terminationStatus == 0)
    {
        w.config[kLCDFontSmoothingKey] = @(lcd);
        [w save];
    }
}

/* The argument that makes the launcher a session watcher (WatchSession) for the process given after it. */
static const char *const kSessionWatchArgument = "--session-watch";
static const int kSessionGraceSeconds = 10;
/* A program that ends within kHandOverSeconds of its start, as Windows' "start" does with a link and a store's game that has
   the store start it, has handed over to another, which may take this long to show something. */
static const int kHandOverSeconds = 60, kHandOverGraceSeconds = 120;

/* Whether a process of this bundle is an application in the Dock or has a window on screen. */
static BOOL BundleApplicationShowing(void)
{
    NSString *bundle = [[[NSBundle mainBundle] bundlePath] stringByStandardizingPath];
    NSString *identifier = [[NSBundle mainBundle] bundleIdentifier];
    NSMutableSet *pids = [NSMutableSet set];
    BOOL showing = NO;

    if (!identifier) return NO;
    for (NSRunningApplication *app in [NSRunningApplication runningApplicationsWithBundleIdentifier:identifier])
    {
        if (app.terminated || ![[app.bundleURL.path stringByStandardizingPath] isEqualToString:bundle]) continue;
        if (app.activationPolicy == NSApplicationActivationPolicyRegular) return YES;
        [pids addObject:@(app.processIdentifier)];
    }
    if (!pids.count) return NO;
    CFArrayRef windows = CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements,
                                                    kCGNullWindowID);
    for (NSDictionary *info in (__bridge NSArray *)windows)
        if ([pids containsObject:info[(__bridge NSString *)kCGWindowOwnerPID]]) { showing = YES; break; }
    if (windows) CFRelease(windows);
    return showing;
}

/* Processes running this bundle's engine (its Wine programs and wineserver), not this one. */
static NSArray *EngineProcesses(BOOL *serverRunning)
{
    NSString *engine = [[[[NSBundle mainBundle] bundlePath] stringByStandardizingPath]
                        stringByAppendingPathComponent:@"Contents/Resources/Engine/"];
    NSMutableArray *pids = [NSMutableArray array];
    char path[PROC_PIDPATHINFO_MAXSIZE];
    int count = proc_listpids(PROC_ALL_PIDS, 0, NULL, 0) / sizeof(pid_t) + 64;
    pid_t *all = calloc(count, sizeof(pid_t));

    *serverRunning = NO;
    count = all ? proc_listpids(PROC_ALL_PIDS, 0, all, count * sizeof(pid_t)) / sizeof(pid_t) : 0;
    for (int i = 0; i < count; i++)
    {
        if (all[i] <= 0 || all[i] == getpid() || proc_pidpath(all[i], path, sizeof(path)) <= 0) continue;
        NSString *exe = @(path);
        if (![exe hasPrefix:engine]) continue;
        if ([exe hasSuffix:@"/wineserver"]) *serverRunning = YES;
        [pids addObject:@(all[i])];
    }
    free(all);
    return pids;
}

/* A Wine process outlives its session only when it never learned that the server is gone (one that was
   starting while the session ended): once no wineserver of this bundle runs, any process of its engine left
   after a few seconds is ended. A session started anew has a wineserver, and nothing is ended then. */
static void EndOrphans(void)
{
    BOOL server;

    sleep(3);
    NSArray *pids = EngineProcesses(&server);
    if (server) return;
    for (NSNumber *pid in pids) kill(pid.intValue, SIGKILL);
}

/* The wrapper's Windows session ends with its application, however that ends (the program exits or
   crashes, or closes its last window and exits). Once the process the launcher became (ExecProgram) has
   exited and, for kSessionGraceSeconds, no process of the wrapper is in the Dock or has a window on screen
   (a program it started may still take over, as from a game's launcher; kHandOverGraceSeconds for the first to show
   something, when the program ended right after its start), wineboot ends the session as a
   Windows logoff does: it asks the programs left to end it (WM_QUERYENDSESSION, WM_ENDSESSION) and ends
   every process. wineserver -k then ends anything still running. A session that ends by itself ends the
   watch. Either way, Wine processes left without a server are ended (EndOrphans). Quitting the wrapper
   (Cmd-Q, the Dock, AppleScript) ends the session through winemac. */
static int WatchSession(pid_t app)
{
    Wrapper *w = [[Wrapper alloc] init];
    __block volatile BOOL serverGone = NO;
    struct kevent change, event;
    int kq = kqueue(), idle = 0, grace;
    time_t start = time(NULL);

    if (kq < 0) return 1;
    EV_SET(&change, app, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, NULL);
    while (kevent(kq, &change, 1, &event, 1, NULL) < 0 && errno == EINTR) {}
    close(kq);
    grace = time(NULL) - start < kHandOverSeconds ? kHandOverGraceSeconds : kSessionGraceSeconds;

    dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
        WaitForWineserver(w);
        serverGone = YES;
    });
    while (!serverGone)
    {
        @autoreleasepool {
            if (BundleApplicationShowing()) idle = 0, grace = kSessionGraceSeconds;
            else idle++;
        }
        if (idle > grace)
        {
            /* as a plain Wine process, not an application of the bundle (see wineskin_endSession in
               winemac's cocoa_app.m) */
            NSMutableDictionary *env = [[w environment] mutableCopy];
            [env removeObjectsForKeys:@[ @"CFProcessPath", @"WINESKIN_APP_PID" ]];
            NSTask *task = StartWineWithEnvironment(w, @[ @"wineboot", @"--end-session", @"--force", @"--kill",
                                                          @"--shutdown" ], nil, @"Session End", env);
            for (int i = 0; i < 300 && task.isRunning; i++) usleep(100000);
            if (task.isRunning) [task terminate];
            KillWine(w);
            EndOrphans();
            return 0;
        }
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 1.0, false);
    }
    EndOrphans();
    return 0;
}

/* Start a session watcher for this process, which is about to become the wrapper's program. */
static void StartSessionWatcher(void)
{
    char pid[16];
    const char *exe = [[[NSBundle mainBundle] executablePath] fileSystemRepresentation];
    pid_t child;

    snprintf(pid, sizeof(pid), "%d", getpid());
    if ((child = fork()) == 0)
    {
        setsid();
        execl(exe, exe, kSessionWatchArgument, pid, (char *)NULL);
        _exit(1);
    }
}

/* Replace this process with Wine running the configured program. */
static void ExecProgram(Wrapper *w, NSArray *extraArgs)
{
    /* Windows' own "start" opens a link, with the program that has its scheme in the registry, and ends */
    NSString *link = [w programLink];
    NSString *program = link ? [w.prefixPath stringByAppendingPathComponent:@"drive_c/windows/system32/start.exe"] : [w programUnixPath];
    NSString *log = LogFilePath(w, @"Last Run");

    KeepDesktopInPrefix(w);
    ApplyDataFolders(w);
    ApplyDisplayScale(w);
    MatchFontSmoothing(w);
    MatchBundleIcon(w);
    /* after the user folders are in place: the environment tells Wine where they are */
    NSMutableDictionary *env = [[w environment] mutableCopy];
    NSMutableArray *args = [link ? LoaderCommand(w, YES, env) : LoaderCommandForProgram(w, program, env) mutableCopy];
    [args addObject:program];
    NSUInteger paths = args.count;
    if (link) [args addObject:link];
    [args addObjectsFromArray:SplitArguments(w.config[kArgumentsKey])];
    /* the profiles that match the program (profiles.m) */
    NSMutableArray *profileArgs = [NSMutableArray array], *profileLog = [NSMutableArray array];
    ApplyProfiles(w.enginePath, w.config, program, env, profileArgs, profileLog);
    [args addObjectsFromArray:profileArgs];
    [args addObjectsFromArray:extraArgs];
    [args removeObject:@""];

    NSString *directory = [w unixPathForStoredPath:w.config[kDirectoryKey]];
    if (!directory || chdir(directory.fileSystemRepresentation))
        chdir([[program stringByDeletingLastPathComponent] fileSystemRepresentation]);
    int fd = open([log fileSystemRepresentation], O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) { dup2(fd, 1); dup2(fd, 2); close(fd); }
    for (NSString *line in profileLog) fprintf(stderr, "WFH Wineskin: %s\n", line.UTF8String);

    for (NSString *key in [[[NSProcessInfo processInfo] environment] allKeys])
        if (!env[key]) unsetenv([key UTF8String]);
    for (NSString *key in env) setenv([key UTF8String], [env[key] UTF8String], 1);

    char **argv = calloc(args.count + 1, sizeof(char *));
    for (NSUInteger i = 0; i < args.count; i++) argv[i] = strdup(i < paths ? [args[i] fileSystemRepresentation] : [args[i] UTF8String]);
    StartSessionWatcher();
    execv(argv[0], argv);
    int error = errno;
    perror("execv");
    ShowLaunchFailure([NSString stringWithFormat:@"%@ could not be started.", [w name]],
                      [NSString stringWithFormat:@"%s (%@)", strerror(error), args[0]]);
    exit(1);
}

#pragma mark - Configuration window

@interface ConfigController : NSObject <NSWindowDelegate, NSOpenSavePanelDelegate, NSTableViewDataSource, NSTableViewDelegate>
@property (strong) Wrapper *wrapper;
@property (strong) NSWindow *window;
@property (strong) NSPopUpButton *programPopUp;
@property (strong) NSPopUpButton *runOtherPopUp;
@property (strong) NSButton *runButton;
@property (strong) NSButton *installButton;
@property (strong) NSButton *doneButton;
@property (strong) NSArray *shortcuts;   /* Choice: what the wrapper's shortcuts open */
@property (strong) NSArray *otherPrograms; /* Choice: its programs that no shortcut opens */
@property (assign) NSUInteger search;
@property (strong) NSTextField *argumentsField;
@property (strong) NSButton *debugLogBox;
@property (strong) NSButton *optionAltBox;
@property (strong) NSButton *commandCtrlBox;
@property (strong) NSButton *documentsBox;
@property (strong) NSButton *fullScreenSpaceBox;
@property (strong) NSButton *msyncBox;
@property (strong) NSArray *graphicsAPIBoxes;
@property (strong) NSTextField *status;
@property (strong) NSProgressIndicator *spinner;
@property (strong) NSMutableArray *busyControls;
@property (strong) NSPanel *chooserPanel;
@property (strong) NSTableView *chooserTable;
@property (strong) NSArray *chooserItems;
@property (assign) NSInteger busyCount;
@end

@implementation ConfigController

- (NSButton *)button:(NSString *)title action:(SEL)action frame:(NSRect)frame
{
    NSButton *b = [[NSButton alloc] initWithFrame:frame];
    b.title = title;
    b.bezelStyle = NSRoundedBezelStyle;
    b.target = self;
    b.action = action;
    [self.window.contentView addSubview:b];
    [self.busyControls addObject:b];
    return b;
}

- (NSPopUpButton *)popUp:(NSRect)frame pullsDown:(BOOL)pullsDown action:(SEL)action
{
    NSPopUpButton *p = [[NSPopUpButton alloc] initWithFrame:frame pullsDown:pullsDown];
    p.target = self;
    p.action = action;
    [self.window.contentView addSubview:p];
    [self.busyControls addObject:p];
    return p;
}

- (NSButton *)checkbox:(NSString *)title key:(NSString *)key frame:(NSRect)frame
{
    NSButton *b = [[NSButton alloc] initWithFrame:frame];
    [b setButtonType:NSSwitchButton];
    b.title = title;
    b.state = [self.wrapper.config[key] boolValue] ? NSOnState : NSOffState;
    b.target = self;
    b.action = @selector(optionChanged:);
    [self.window.contentView addSubview:b];
    return b;
}

- (NSTextField *)label:(NSString *)text frame:(NSRect)frame bold:(BOOL)bold
{
    NSTextField *l = [[NSTextField alloc] initWithFrame:frame];
    l.stringValue = text;
    l.bezeled = NO; l.drawsBackground = NO; l.editable = NO; l.selectable = NO;
    l.font = bold ? [NSFont boldSystemFontOfSize:13] : [NSFont systemFontOfSize:12];
    [self.window.contentView addSubview:l];
    return l;
}

- (void)show
{
    self.busyControls = [NSMutableArray array];
    self.window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 560, 484)
                                              styleMask:NSTitledWindowMask | NSClosableWindowMask | NSMiniaturizableWindowMask
                                                backing:NSBackingStoreBuffered defer:NO];
    self.window.title = [NSString stringWithFormat:@"%@ — WFH Wineskin", [self.wrapper name]];
    self.window.delegate = self;
    [self.window center];

    CGFloat y = 444;
    [self label:@"Install" frame:NSMakeRect(20, y, 520, 20) bold:YES];
    y -= 34;
    self.installButton = [self button:@"Install Software…" action:@selector(installSoftware:) frame:NSMakeRect(14, y, 170, 32)];
    [self button:@"Open C: Drive" action:@selector(openDriveC:) frame:NSMakeRect(186, y, 170, 32)];

    y -= 40;
    [self label:@"Program" frame:NSMakeRect(20, y, 520, 20) bold:YES];
    y -= 28;
    self.programPopUp = [self popUp:NSMakeRect(17, y - 4, 416, 26) pullsDown:NO action:@selector(programPicked:)];
    self.runButton = [self button:@"Run" action:@selector(runProgram:) frame:NSMakeRect(434, y - 6, 110, 32)];
    y -= 32;
    [self label:@"Arguments:" frame:NSMakeRect(20, y - 2, 80, 20) bold:NO];
    self.argumentsField = [[NSTextField alloc] initWithFrame:NSMakeRect(100, y, 330, 22)];
    self.argumentsField.target = self;
    self.argumentsField.action = @selector(optionChanged:);
    [self.window.contentView addSubview:self.argumentsField];
    self.runOtherPopUp = [self popUp:NSMakeRect(437, y - 2, 106, 26) pullsDown:YES action:@selector(otherPicked:)];

    y -= 8;
    y -= 40;
    [self label:@"Tools" frame:NSMakeRect(20, y, 520, 20) bold:YES];
    y -= 34;
    [self button:@"Wine Configuration" action:@selector(winecfg:) frame:NSMakeRect(14, y, 170, 32)];
    [self button:@"Registry Editor" action:@selector(regedit:) frame:NSMakeRect(186, y, 170, 32)];
    [self button:@"Command Prompt" action:@selector(cmd:) frame:NSMakeRect(358, y, 186, 32)];
    y -= 32;
    [self button:@"Task Manager" action:@selector(taskmgr:) frame:NSMakeRect(14, y, 170, 32)];
    [self button:@"Show Logs" action:@selector(showLogs:) frame:NSMakeRect(186, y, 170, 32)];
    NSButton *kill = [self button:@"Kill Wine Processes" action:@selector(killWine:) frame:NSMakeRect(358, y, 186, 32)];
    [self.busyControls removeObject:kill];

    y -= 40;
    [self label:@"Options" frame:NSMakeRect(20, y, 520, 20) bold:YES];
    y -= 24;
    self.optionAltBox = [self checkbox:@"Option keys act as Alt" key:kOptionAsAltKey frame:NSMakeRect(20, y, 250, 20)];
    self.commandCtrlBox = [self checkbox:@"Command keys act as Control" key:kCommandAsControlKey frame:NSMakeRect(290, y, 250, 20)];
    self.commandCtrlBox.state = CommandAsControl(self.wrapper.config) ? NSOnState : NSOffState;
    y -= 24;
    self.documentsBox = [self checkbox:@"Documents in Application Support" key:kDocumentsInSupportKey frame:NSMakeRect(20, y, 250, 20)];
    self.documentsBox.toolTip = @"Keep what the program saves to Documents in ~/Library/Application Support instead of your Documents folder.";
    self.msyncBox = [self checkbox:@"Fast synchronization (msync)" key:kMsyncKey frame:NSMakeRect(290, y, 250, 20)];
    self.msyncBox.state = Msync(self.wrapper.config) ? NSOnState : NSOffState;
    self.msyncBox.toolTip = @"Wine's events, semaphores and mutexes work without a round trip to the wineserver, "
        @"which speeds up many games. Takes effect the next time the program starts with no other program "
        @"of this app running.";
    y -= 24;
    self.fullScreenSpaceBox = [self checkbox:@"Full screen in its own Space" key:kFullScreenSpaceKey frame:NSMakeRect(20, y, 250, 20)];
    self.fullScreenSpaceBox.state = FullScreenSpace(self.wrapper.config) ? NSOnState : NSOffState;
    self.fullScreenSpaceBox.toolTip = @"A fullscreen program goes full screen in a Space of its own, as with the green button, "
        @"and its resolution changes are scaled to the screen instead of changing your display's resolution.";
    self.debugLogBox = [self checkbox:@"Write a debug log of each run" key:kDebugLogKey frame:NSMakeRect(290, y, 250, 20)];
    y -= 30;
    [self label:kGraphicsAPIsLabel frame:NSMakeRect(20, y, 165, 20) bold:NO];
    NSMutableArray *boxes = [NSMutableArray array];
    CGFloat x = 186;
    for (NSString *title in @[ @"DirectX 10", @"DirectX 11", @"DirectX 12", @"Vulkan" ])
    {
        NSString *key = GraphicsAPIKeys()[boxes.count];
        NSButton *box = [self checkbox:title key:key frame:NSMakeRect(x, y, 90, 20)];
        box.state = GraphicsAPIEnabled(self.wrapper.config, key) ? NSOnState : NSOffState;
        [boxes addObject:box];
        [self.busyControls addObject:box];
        x += 90;
    }
    self.graphicsAPIBoxes = boxes;

    self.spinner = [[NSProgressIndicator alloc] initWithFrame:NSMakeRect(20, 18, 16, 16)];
    self.spinner.style = NSProgressIndicatorSpinningStyle;
    self.spinner.controlSize = NSSmallControlSize;
    self.spinner.displayedWhenStopped = NO;
    [self.window.contentView addSubview:self.spinner];
    self.status = [self label:@"Hold ⌘ while opening this app to return to this window."
                        frame:NSMakeRect(42, 16, 380, 20) bold:NO];
    self.status.textColor = [NSColor disabledControlTextColor];
    self.doneButton = [self button:@"Done" action:@selector(done:) frame:NSMakeRect(434, 10, 110, 32)];
    [self.busyControls removeObject:self.doneButton];

    [self refresh];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
    [NSApp activateIgnoringOtherApps:YES];
    [self.window makeKeyAndOrderFront:nil];

    if (![self.wrapper prefixExists]) [self createPrefix];
}

/* What the wrapper opens; nil for nothing yet. */
- (Choice *)currentChoice
{
    Wrapper *w = self.wrapper;
    NSString *program = [w programLink] ?: [w programUnixPath];
    if (!program) return nil;
    Choice *choice = [Choice choiceWithProgram:program];
    if ([w.config[kProgramNameKey] length]) choice.name = w.config[kProgramNameKey];
    choice.arguments = [w.config[kArgumentsKey] length] ? w.config[kArgumentsKey] : nil;
    return choice;
}

- (void)refresh
{
    self.argumentsField.stringValue = self.wrapper.config[kArgumentsKey] ?: @"";
    [self findPrograms];
}

/* Fills the two menus with what is on the C: drive: its shortcuts at once, and the programs when they have been
   looked for, which takes a moment on a large drive. */
- (void)findPrograms
{
    NSUInteger search = ++self.search;

    self.shortcuts = ShortcutChoices([self.wrapper driveCPath], DataFolderPath(self.wrapper));
    [self fillMenus];
    dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
        NSArray *programs = [self programs];
        /* in the default mode: not while one of the menus is open */
        CFRunLoopPerformBlock(CFRunLoopGetMain(), kCFRunLoopDefaultMode, ^{
            if (search != self.search) return;
            self.otherPrograms = [self choicesForPrograms:programs without:self.shortcuts];
            [self fillMenus];
        });
        CFRunLoopWakeUp(CFRunLoopGetMain());
    });
}

/* The programs that no shortcut is there for, by name; two of one name with their folders. Those in the folder of a
   program that has a shortcut, or below it, are that program's helpers (Steam has thirty). */
- (NSArray *)choicesForPrograms:(NSArray *)programs without:(NSArray *)shortcuts
{
    NSMutableArray *choices = [NSMutableArray array];
    NSMutableSet *folders = [NSMutableSet set], *opened = [NSMutableSet set];
    NSCountedSet *names = [NSCountedSet set];
    NSString *driveC = [self.wrapper driveCPath].lowercaseString;

    for (Choice *shortcut in shortcuts)
    {
        NSString *program = shortcut.program.lowercaseString, *folder = [program stringByDeletingLastPathComponent];
        [opened addObject:program];
        /* a folder that programs share is nobody's own */
        if (!shortcut.isLink && ![folder isEqualToString:driveC] &&
            ![@[ @"program files", @"program files (x86)", @"programs" ] containsObject:folder.lastPathComponent])
            [folders addObject:folder];
    }
    for (NSString *path in programs)
    {
        NSString *folder = path.lowercaseString;
        BOOL helper = [opened containsObject:folder];

        while (!helper && folder.length > driveC.length)
            helper = [folders containsObject:folder = [folder stringByDeletingLastPathComponent]];
        if (helper) continue;
        [choices addObject:[Choice choiceWithProgram:path]];
        [names addObject:path.lastPathComponent.lowercaseString];
    }
    for (Choice *choice in choices)
        if ([names countForObject:choice.name.lowercaseString] > 1)
            choice.name = [NSString stringWithFormat:@"%@ — %@", choice.name,
                           [choice.program stringByDeletingLastPathComponent].lastPathComponent];
    [choices sortUsingComparator:^NSComparisonResult(Choice *a, Choice *b) { return [a.name localizedStandardCompare:b.name]; }];
    return choices;
}

- (void)fillMenus
{
    Choice *current = [self currentChoice];

    for (NSPopUpButton *popUp in @[ self.programPopUp, self.runOtherPopUp ])
    {
        NSMenu *menu = [[NSMenu alloc] initWithTitle:@""];
        NSMenuItem *selected = nil;
        menu.autoenablesItems = NO;
        if (popUp == self.runOtherPopUp) [menu addItemWithTitle:@"Run Other" action:NULL keyEquivalent:@""];
        for (NSArray *choices in @[ self.shortcuts ?: @[], self.otherPrograms ?: @[] ])
        {
            if (choices.count && menu.numberOfItems > (popUp == self.runOtherPopUp)) [menu addItem:[NSMenuItem separatorItem]];
            for (Choice *choice in choices)
            {
                NSMenuItem *item = [menu addItemWithTitle:choice.name action:NULL keyEquivalent:@""];
                item.representedObject = choice;
                /* chosen by that shortcut, or the same program run the same way */
                if (current && !selected && [choice.program caseInsensitiveCompare:current.program] == NSOrderedSame &&
                    ([choice.name isEqualToString:current.name] || [choice isEqual:current])) selected = item;
            }
        }
        if (popUp == self.programPopUp && !selected)
        {
            selected = [menu insertItemWithTitle:current ? current.name : @"No Program Chosen" action:NULL keyEquivalent:@"" atIndex:0];
            selected.representedObject = current;
            selected.enabled = current != nil;
            if (menu.numberOfItems > 1) [menu insertItem:[NSMenuItem separatorItem] atIndex:1];
        }
        if (menu.numberOfItems > 1) [menu addItem:[NSMenuItem separatorItem]];
        [menu addItemWithTitle:@"Other…" action:NULL keyEquivalent:@""];
        popUp.menu = menu;
        if (popUp == self.programPopUp) [popUp selectItem:selected];
    }
    self.runButton.enabled = !self.busyCount && [self.wrapper canRun];
    /* Return does what comes next */
    self.installButton.keyEquivalent = current ? @"" : @"\r";
    self.doneButton.keyEquivalent = current ? @"\r" : @"";
}

- (void)setBusy:(BOOL)busy message:(NSString *)message
{
    self.busyCount += busy ? 1 : -1;
    BOOL anyBusy = self.busyCount > 0;
    for (NSControl *c in self.busyControls) c.enabled = !anyBusy;
    self.runButton.enabled = !anyBusy && [self.wrapper canRun];
    if (anyBusy) [self.spinner startAnimation:nil]; else [self.spinner stopAnimation:nil];
    self.status.stringValue = message ?: @"";
}

/* Run Wine in the background; the completion runs on the main thread once the task and, when asked,
   every process of the prefix have exited. */
- (void)runWine:(NSArray *)args directory:(NSString *)directory log:(NSString *)log
        message:(NSString *)message waitServer:(BOOL)waitServer completion:(void (^)(int status))completion
{
    [self setBusy:YES message:message];
    Wrapper *w = self.wrapper;
    dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
        NSTask *task = StartWine(w, args, directory, log);
        [task waitUntilExit];
        if (waitServer) WaitForWineserver(w);
        int status = task.terminationStatus;
        dispatch_async(dispatch_get_main_queue(), ^{
            [self setBusy:NO message:@""];
            if (completion) completion(status);
        });
    });
}

/* Moves what the user put on drive C of an incomplete prefix (the program's folder, typically) into the new
   prefix: items the new one doesn't have, and in a folder both have, the entries the new one doesn't have.
   Windows' own folder and the user folders stay behind, and the rest of the old prefix goes to the Trash. */
static void RecoverIncompletePrefix(NSString *old, NSString *prefix)
{
    NSFileManager *fm = [NSFileManager defaultManager];
    NSString *oldC = [old stringByAppendingPathComponent:@"drive_c"], *newC = [prefix stringByAppendingPathComponent:@"drive_c"];

    for (NSString *item in [fm contentsOfDirectoryAtPath:oldC error:NULL])
    {
        NSString *src = [oldC stringByAppendingPathComponent:item], *dst = [newC stringByAppendingPathComponent:item];
        BOOL isDir = NO;

        if ([item isEqualToString:@"windows"] || [item isEqualToString:@"users"]) continue;
        if (![fm fileExistsAtPath:dst isDirectory:&isDir])
            [fm moveItemAtPath:src toPath:dst error:NULL];
        else if (isDir)
            for (NSString *entry in [fm contentsOfDirectoryAtPath:src error:NULL])
                if (![fm fileExistsAtPath:[dst stringByAppendingPathComponent:entry]])
                    [fm moveItemAtPath:[src stringByAppendingPathComponent:entry]
                                toPath:[dst stringByAppendingPathComponent:entry] error:NULL];
    }
    [[NSWorkspace sharedWorkspace] recycleURLs:@[ [NSURL fileURLWithPath:old] ] completionHandler:nil];
}

- (void)createPrefix
{
    NSFileManager *fm = [NSFileManager defaultManager];
    NSString *prefix = self.wrapper.prefixPath, *old = nil;

    /* what an incomplete prefix (prefixExists) has moves aside; a new one is made, and what was put on its drive C follows */
    for (NSString *item in @[ @"drive_c", @"dosdevices", @"system.reg", @"user.reg", @"userdef.reg", @".update-timestamp" ])
    {
        NSString *path = [prefix stringByAppendingPathComponent:item];

        if (![fm attributesOfItemAtPath:path error:NULL]) continue;
        if (!old)
        {
            old = [prefix stringByAppendingPathComponent:@"Incomplete"];
            for (int i = 2; [fm fileExistsAtPath:old]; i++)
                old = [prefix stringByAppendingPathComponent:[NSString stringWithFormat:@"Incomplete %d", i]];
            if (![fm createDirectoryAtPath:old withIntermediateDirectories:YES attributes:nil error:NULL])
            {
                old = nil;
                break;
            }
        }
        [fm moveItemAtPath:path toPath:[old stringByAppendingPathComponent:item] error:NULL];
    }
    [self runWine:@[ @"wineboot", @"--init" ] directory:nil log:@"Prefix Creation"
          message:@"Creating the Windows environment…" waitServer:YES completion:^(int status) {
        if (![self.wrapper prefixExists]) {
            NSAlert *alert = [[NSAlert alloc] init];
            alert.messageText = @"The Windows environment could not be created.";
            alert.informativeText = @"See “Prefix Creation.log” in the wrapper's logs.";
            [alert runModal];
            return;
        }
        if (old) RecoverIncompletePrefix(old, prefix);
        KeepDesktopInPrefix(self.wrapper);
        ApplyDataFolders(self.wrapper);
        self.wrapper.config[kRetinaModeKey] = @(MainDisplayIsRetina());
        [self.wrapper save];
        ApplyRegistryOptions(self.wrapper, YES);
        self.status.stringValue = @"Ready.";
    }];
}

/* Runs an open panel and takes it off the screen at once: its own ordering out waits for the main run loop,
   which a sheet or a modal alert that follows would keep waiting, with the panel in front of it. */
- (NSInteger)runPanel:(NSOpenPanel *)panel
{
    NSInteger result = [panel runModal];

    [panel orderOut:nil];
    return result;
}

- (NSOpenPanel *)exePanel
{
    NSOpenPanel *panel = [NSOpenPanel openPanel];
    panel.allowedFileTypes = @[ @"exe", @"EXE", @"msi", @"MSI", @"bat", @"BAT" ];
    panel.allowsOtherFileTypes = NO;
    panel.canChooseDirectories = NO;
    return panel;
}

- (NSArray *)argsForFile:(NSString *)path
{
    NSString *ext = path.pathExtension.lowercaseString;
    if ([ext isEqualToString:@"msi"]) return @[ @"msiexec", @"/i", path ];
    if ([ext isEqualToString:@"bat"]) return @[ @"cmd", @"/c", path ];
    return @[ path ];
}

/* Brings software into the wrapper: an installer runs, and a folder or a zip file is copied to the C: drive. */
- (void)installSoftware:(id)sender
{
    NSOpenPanel *panel = [self exePanel];
    panel.allowedFileTypes = @[ @"exe", @"EXE", @"msi", @"MSI", @"bat", @"BAT", @"zip", @"ZIP" ];
    panel.canChooseDirectories = YES;
    panel.prompt = @"Install";
    panel.message = @"Choose an installer, or the folder or zip file of a program that needs no installer.";
    if ([self runPanel:panel] != NSFileHandlingPanelOKButton) return;

    NSString *path = panel.URL.path.stringByStandardizingPath;
    BOOL isDir = NO;
    [[NSFileManager defaultManager] fileExistsAtPath:path isDirectory:&isDir];
    if (!isDir && ![path.pathExtension.lowercaseString isEqualToString:@"zip"]) [self runInstaller:path copiedTo:nil];
    else if (isDir && [self isInWrapper:path])
        self.status.stringValue = [NSString stringWithFormat:@"%@ is already on the C: drive.", path.lastPathComponent];
    else [self importIntoWrapper:path];
}

/* Whether a file is on the C: drive, the Windows user's folder in Application Support with it. */
- (BOOL)isInWrapper:(NSString *)path
{
    for (NSString *folder in @[ [self.wrapper driveCPath], DataFolderPath(self.wrapper) ])
        if ([path.stringByResolvingSymlinksInPath hasPrefix:[folder.stringByResolvingSymlinksInPath stringByAppendingString:@"/"]]) return YES;
    return NO;
}

/* Runs an installer: what it puts into the Windows user's folder and registry is the wrapper's. One that came in a zip
   file or a folder of its own was copied to the C: drive to run; that copy goes when it has installed something. */
- (void)runInstaller:(NSString *)installer copiedTo:(NSString *)copy
{
    NSArray *before = [self allChoices];
    self.wrapper.installing = YES;
    [self runWine:[self argsForFile:installer] directory:[installer stringByDeletingLastPathComponent]
              log:@"Install" message:@"Installing… (the installer runs in its own windows)" waitServer:YES
       completion:^(int status) {
        self.wrapper.installing = NO;
        NSMutableArray *added = [[self allChoices] mutableCopy];
        [added removeObjectsInArray:before];
        if (copy && added.count) [[NSFileManager defaultManager] removeItemAtPath:copy error:NULL];
        [self refresh];
        if (added.count) [self offerChoices:added status:@"Installed."];
        else self.status.stringValue = @"The installer added no programs.";
    }];
}

/* The installer in a folder that has no program: the one nearest its top. nil when there is none. */
- (NSString *)installerInFolder:(NSString *)folder
{
    NSString *best = nil;
    for (NSString *item in [[NSFileManager defaultManager] enumeratorAtPath:folder])
    {
        NSString *name = item.lastPathComponent.lowercaseString;
        if ([name hasPrefix:@"unins"] || [name rangeOfString:@"redist"].location != NSNotFound) continue;
        if (![@[ @"exe", @"msi" ] containsObject:name.pathExtension]) continue;
        if (!best || item.pathComponents.count < best.pathComponents.count) best = item;
    }
    return best ? [folder stringByAppendingPathComponent:best] : nil;
}

/* What the wrapper can open, shortcuts first. */
- (NSArray *)allChoices
{
    NSArray *shortcuts = ShortcutChoices([self.wrapper driveCPath], DataFolderPath(self.wrapper));
    return [shortcuts arrayByAddingObjectsFromArray:[self choicesForPrograms:[self programs] without:shortcuts]];
}

- (void)otherPicked:(id)sender
{
    Choice *choice = self.runOtherPopUp.selectedItem.representedObject;
    if (choice || (choice = [self chooseOther:@"Choose a program to run."])) [self runChoice:choice];
}

/* Runs something once as the wrapper's own program runs, with the person's folders and registry. */
- (void)runChoice:(Choice *)choice
{
    NSArray *args = choice.isLink ? @[ @"start", choice.program ] : [self argsForFile:choice.program];
    NSString *directory = choice.directory ?: choice.isLink ? nil : [choice.program stringByDeletingLastPathComponent];

    self.wrapper.runningProgram = YES;
    [self runWine:[args arrayByAddingObjectsFromArray:SplitArguments(choice.arguments)] directory:choice.directory ?: directory
              log:@"Other Program" message:[NSString stringWithFormat:@"Running %@…", choice.name]
       waitServer:YES completion:^(int status) {
        self.wrapper.runningProgram = NO;
        [self refresh];  /* a store may have made shortcuts for what it installed */
    }];
}

/* Asks for a program or a shortcut on the C: drive. Only what is in the wrapper can be run from it: for a program
   outside, it offers to bring that in. nil when nothing was chosen. */
- (Choice *)chooseOther:(NSString *)message
{
    NSOpenPanel *panel = [self exePanel];
    NSString *driveC = [self.wrapper driveCPath], *data = DataFolderPath(self.wrapper), *current = [self.wrapper programUnixPath];

    panel.allowedFileTypes = @[ @"exe", @"EXE", @"bat", @"BAT", @"lnk", @"LNK", @"url", @"URL" ];
    panel.message = message;
    panel.delegate = self;
    panel.directoryURL = [NSURL fileURLWithPath:current ? [current stringByDeletingLastPathComponent] : driveC];
    if ([self runPanel:panel] != NSFileHandlingPanelOKButton) return nil;

    NSString *path = panel.URL.path.stringByStandardizingPath;
    if ([@[ @"lnk", @"url" ] containsObject:path.pathExtension.lowercaseString])
    {
        Choice *choice = ReadShortcut(path, driveC, data);
        if (!choice)
            [self tell:[NSString stringWithFormat:@"“%@” opens no program in “%@”.", path.lastPathComponent, [self.wrapper name]] information:@""];
        return choice;
    }
    if ([self isInWrapper:path]) return [Choice choiceWithProgram:path];

    NSAlert *alert = [[NSAlert alloc] init];
    alert.messageText = [NSString stringWithFormat:@"“%@” isn’t in “%@” yet.", path.lastPathComponent, [self.wrapper name]];
    alert.informativeText = @"If it is an installer, run it. If it is the program itself, copy it in.";
    [alert addButtonWithTitle:@"Run Installer"];
    [alert addButtonWithTitle:@"Cancel"];
    [alert addButtonWithTitle:@"Copy In"];
    [alert beginSheetModalForWindow:self.window completionHandler:^(NSModalResponse answer) {
        [alert.window orderOut:nil];
        if (answer == NSAlertFirstButtonReturn) [self runInstaller:path copiedTo:nil];
        else if (answer == NSAlertThirdButtonReturn) [self importIntoWrapper:path];
    }];
    return nil;
}

- (void)tell:(NSString *)message information:(NSString *)information
{
    NSAlert *alert = [[NSAlert alloc] init];
    alert.messageText = message;
    alert.informativeText = information;
    [alert beginSheetModalForWindow:self.window completionHandler:nil];
}

/* Whether a folder, by its path on the C: drive in lower case, holds programs of Windows itself or what comes with it:
   nothing a wrapper is for. */
- (BOOL)isWindowsOwnFolder:(NSString *)path
{
    if ([path isEqualToString:@"/windows"] || [path isEqualToString:@"/programdata"]) return YES;
    for (NSString *name in @[ @"/common files", @"/internet explorer", @"/windows media player", @"/windows nt" ])
        if ([path hasSuffix:name]) return YES;
    return NO;
}

/* The panels that choose a program of the wrapper dim Windows' own folders. */
- (BOOL)panel:(id)sender shouldEnableURL:(NSURL *)url
{
    NSString *path = url.path.stringByResolvingSymlinksInPath, *driveC = [self.wrapper driveCPath].stringByResolvingSymlinksInPath;

    if (![path hasPrefix:[driveC stringByAppendingString:@"/"]]) return YES;
    for (path = [path substringFromIndex:driveC.length].lowercaseString; path.length > 1; path = [path stringByDeletingLastPathComponent])
        if ([self isWindowsOwnFolder:path]) return NO;
    return YES;
}

/* The programs in the C: drive. Uninstallers and setup programs are left out, as are Windows' own folders
   and the programs Wine installs in every prefix. */
- (NSArray *)programs
{
    NSMutableArray *found = [NSMutableArray array];
    NSString *root = [self.wrapper driveCPath];
    NSFileManager *fm = [NSFileManager defaultManager];
    NSDirectoryEnumerator *e = [fm enumeratorAtURL:[NSURL fileURLWithPath:root]
                        includingPropertiesForKeys:@[ NSURLContentModificationDateKey, NSURLIsDirectoryKey ]
                                           options:NSDirectoryEnumerationSkipsHiddenFiles errorHandler:nil];
    for (NSURL *url in e) {
        NSString *rel = [url.path substringFromIndex:root.length];
        NSString *lower = rel.lowercaseString;
        /* of the users' folders, the per-user install places of the Wineskin user (AppData\Local, but its Temp and
           Microsoft) */
        if (([lower isEqualToString:@"/users"] || [lower hasPrefix:@"/users/"]) &&
            ![@[ @"/users", @"/users/wineskin", @"/users/wineskin/appdata", @"/users/wineskin/appdata/local" ] containsObject:lower] &&
            (![lower hasPrefix:@"/users/wineskin/appdata/local/"] || [lower hasSuffix:@"/appdata/local/temp"] ||
             [lower hasSuffix:@"/appdata/local/microsoft"])) {
            [e skipDescendants];
            continue;
        }
        if ([self isWindowsOwnFolder:lower]) {
            [e skipDescendants];
            continue;
        }
        if (![lower hasSuffix:@".exe"]) continue;
        NSString *name = lower.lastPathComponent;
        BOOL skip = [name hasPrefix:@"unins"];
        for (NSString *word in @[ @"setup", @"install", @"crash", @"redist", @"vcredist" ])
            if ([name rangeOfString:word].location != NSNotFound) skip = YES;
        if (skip) continue;
        [found addObject:url.path];
    }
    return found;
}

/* Asks whether the wrapper opens one of the things just added, when it opens nothing yet. Of programs without a
   shortcut, the largest is first: a game's own executable is usually its largest. */
- (void)offerChoices:(NSArray *)added status:(NSString *)status
{
    unsigned long long (^size)(Choice *) = ^unsigned long long(Choice *choice) {
        return [[[NSFileManager defaultManager] attributesOfItemAtPath:choice.program error:NULL] fileSize];
    };
    self.status.stringValue = status;
    if ([self currentChoice]) return;
    self.chooserItems = [added sortedArrayWithOptions:NSSortStable usingComparator:^NSComparisonResult(Choice *a, Choice *b) {
        BOOL as = [self.shortcuts containsObject:a], bs = [self.shortcuts containsObject:b];
        if (as != bs) return as ? NSOrderedAscending : NSOrderedDescending;
        if (as) return NSOrderedSame;
        unsigned long long sa = size(a), sb = size(b);
        return sa > sb ? NSOrderedAscending : sa < sb ? NSOrderedDescending : NSOrderedSame;
    }];
    self.chooserPanel = [[NSPanel alloc] initWithContentRect:NSMakeRect(0, 0, 420, 260)
                                                   styleMask:NSTitledWindowMask backing:NSBackingStoreBuffered defer:NO];
    NSView *content = self.chooserPanel.contentView;
    NSTextField *title = [[NSTextField alloc] initWithFrame:NSMakeRect(20, 222, 380, 20)];
    title.stringValue = [NSString stringWithFormat:@"What should “%@” open?", [self.wrapper name]];
    title.bezeled = NO; title.drawsBackground = NO; title.editable = NO;
    title.font = [NSFont boldSystemFontOfSize:13];
    [content addSubview:title];
    NSScrollView *scroll = [[NSScrollView alloc] initWithFrame:NSMakeRect(20, 56, 380, 158)];
    scroll.hasVerticalScroller = YES;
    scroll.borderType = NSBezelBorder;
    self.chooserTable = [[NSTableView alloc] initWithFrame:scroll.bounds];
    NSTableColumn *col = [[NSTableColumn alloc] initWithIdentifier:@"name"];
    col.width = 360;
    col.editable = NO;  /* Return chooses */
    [self.chooserTable addTableColumn:col];
    self.chooserTable.headerView = nil;
    self.chooserTable.dataSource = self;
    self.chooserTable.delegate = self;
    self.chooserTable.target = self;
    self.chooserTable.doubleAction = @selector(chooserOK:);
    scroll.documentView = self.chooserTable;
    [content addSubview:scroll];
    [self.chooserTable selectRowIndexes:[NSIndexSet indexSetWithIndex:0] byExtendingSelection:NO];
    NSButton *ok = [[NSButton alloc] initWithFrame:NSMakeRect(310, 12, 96, 32)];
    ok.title = @"Choose"; ok.bezelStyle = NSRoundedBezelStyle; ok.keyEquivalent = @"\r";
    ok.target = self; ok.action = @selector(chooserOK:);
    [content addSubview:ok];
    NSButton *cancel = [[NSButton alloc] initWithFrame:NSMakeRect(214, 12, 96, 32)];
    cancel.title = @"Not Now"; cancel.bezelStyle = NSRoundedBezelStyle; cancel.keyEquivalent = @"\033";
    cancel.target = self; cancel.action = @selector(chooserCancel:);
    [content addSubview:cancel];
    [NSApp beginSheet:self.chooserPanel modalForWindow:self.window modalDelegate:nil didEndSelector:NULL contextInfo:NULL];
}

- (NSInteger)numberOfRowsInTableView:(NSTableView *)tableView { return self.chooserItems.count; }

- (id)tableView:(NSTableView *)tableView objectValueForTableColumn:(NSTableColumn *)column row:(NSInteger)row
{
    return [self.chooserItems[row] name];
}

- (void)endChooser
{
    [NSApp endSheet:self.chooserPanel];
    [self.chooserPanel orderOut:nil];
    self.chooserPanel = nil;
}

- (void)chooserOK:(id)sender
{
    NSInteger row = self.chooserTable.selectedRow;
    Choice *choice = row >= 0 ? self.chooserItems[row] : nil;

    /* the sheet goes first: choosing can end in an alert */
    [self endChooser];
    if (choice) [self setChoice:choice];
}

- (void)chooserCancel:(id)sender { [self endChooser]; }

- (void)programPicked:(id)sender
{
    NSMenuItem *item = self.programPopUp.selectedItem;
    Choice *choice = item.representedObject;

    if (!choice)
    {
        [self fillMenus];  /* the menu shows the wrapper's again while the panel is open */
        choice = [self chooseOther:@"Choose the program this app opens."];
    }
    else if ([choice isEqual:[self currentChoice]] && [choice.name isEqualToString:[self currentChoice].name]) return;
    if (choice) [self setChoice:choice];
}

/* Gives the bundle the identifier of what it opens now (UpdateIdentity()), when the window goes: the wrapper is
   opened under it the next time, while this window is the application that was opened. */
- (void)finishIdentity
{
    BOOL configChanged;
    UpdateIdentity(self.wrapper.config, &configChanged);
    if (configChanged) [self.wrapper save];
}

/* Makes something what the wrapper opens. */
- (void)setChoice:(Choice *)choice
{
    NSMutableDictionary *c = self.wrapper.config;
    c[kProgramKey] = choice.isLink ? choice.program : [self.wrapper storedPathForUnixPath:choice.program];
    c[kArgumentsKey] = choice.arguments ?: @"";
    [c removeObjectsForKeys:@[ kProgramNameKey, kDirectoryKey, kProgramIconKey, kIconProgramKey ]];
    if (choice.isLink || ![choice.name hasPrefix:choice.program.lastPathComponent]) c[kProgramNameKey] = choice.name;
    if (choice.directory) c[kDirectoryKey] = [self.wrapper storedPathForUnixPath:choice.directory];
    if (choice.icon) c[kProgramIconKey] = [self.wrapper storedPathForUnixPath:choice.icon];
    [self.wrapper save];
    MatchBundleIcon(self.wrapper);
    [self refresh];
    self.status.stringValue = [NSString stringWithFormat:@"%@ will run when this app opens.", choice.name];
}

/* The programs in a folder of the C: drive, as -programs finds them in the whole drive. */
- (NSArray *)programsInFolder:(NSString *)folder
{
    NSMutableArray *found = [NSMutableArray array];
    for (NSString *path in [self programs])
        if ([path hasPrefix:[folder stringByAppendingString:@"/"]]) [found addObject:path];
    return found;
}

/* A new folder for a copy in C:\Programs, named after "name" (with a number added when it is taken). */
- (NSString *)newProgramsFolderFor:(NSString *)name
{
    NSString *programs = [[self.wrapper driveCPath] stringByAppendingPathComponent:@"Programs"];
    NSFileManager *fm = [NSFileManager defaultManager];
    NSString *folder = [programs stringByAppendingPathComponent:name];
    int n = 2;

    [fm createDirectoryAtPath:programs withIntermediateDirectories:YES attributes:nil error:NULL];
    while ([fm fileExistsAtPath:folder])
        folder = [programs stringByAppendingPathComponent:[NSString stringWithFormat:@"%@ %d", name, n++]];
    return folder;
}

/* Asks whether to run the installer that is all that a zip file or folder has. */
- (void)offerInstaller:(NSString *)installer of:(NSString *)source copiedTo:(NSString *)folder
{
    NSAlert *alert = [[NSAlert alloc] init];
    alert.messageText = [NSString stringWithFormat:@"“%@” has an installer in it.", source.lastPathComponent];
    alert.informativeText = [NSString stringWithFormat:@"Do you want to run “%@”?", installer.lastPathComponent];
    [alert addButtonWithTitle:@"Run Installer"];
    [alert addButtonWithTitle:@"Cancel"];
    self.status.stringValue = @"";
    [alert beginSheetModalForWindow:self.window completionHandler:^(NSModalResponse answer) {
        [alert.window orderOut:nil];
        if (answer == NSAlertFirstButtonReturn) [self runInstaller:installer copiedTo:folder];
        else [[NSFileManager defaultManager] removeItemAtPath:folder error:NULL];
    }];
}

/* Copies a program, a folder or a zip file from outside the wrapper into C:\Programs, in the background,
   then offers its programs (-offerChoices:status:). */
- (void)importIntoWrapper:(NSString *)source
{
    NSFileManager *fm = [NSFileManager defaultManager];
    NSString *ext = source.pathExtension.lowercaseString;
    BOOL isDir = NO, wholeFolder = NO;
    NSString *program = nil, *folder, *copySource = source;

    [fm fileExistsAtPath:source isDirectory:&isDir];
    if (!isDir && ![ext isEqualToString:@"zip"]) {
        /* a program that sits beside libraries rarely runs without them */
        NSString *dir = [source stringByDeletingLastPathComponent];
        for (NSString *name in [fm contentsOfDirectoryAtPath:dir error:NULL])
            if ([name.pathExtension.lowercaseString isEqualToString:@"dll"]) { wholeFolder = YES; break; }
        if (wholeFolder) {
            NSAlert *alert = [[NSAlert alloc] init];
            alert.messageText = [NSString stringWithFormat:@"Copy the whole folder “%@” into the wrapper?", dir.lastPathComponent];
            alert.informativeText = @"The program’s folder has libraries it probably needs. The program alone may not run without them.";
            [alert addButtonWithTitle:@"Copy Folder"];
            [alert addButtonWithTitle:@"Copy Program Only"];
            [alert addButtonWithTitle:@"Cancel"];
            NSInteger answer = [alert runModal];
            if (answer == NSAlertThirdButtonReturn) return;
            wholeFolder = answer == NSAlertFirstButtonReturn;
        }
        if (wholeFolder) copySource = dir;
        folder = [self newProgramsFolderFor:(wholeFolder ? dir : source).lastPathComponent.stringByDeletingPathExtension];
        program = [folder stringByAppendingPathComponent:source.lastPathComponent];
    }
    else folder = [self newProgramsFolderFor:isDir ? source.lastPathComponent : source.lastPathComponent.stringByDeletingPathExtension];

    self.status.stringValue = [NSString stringWithFormat:@"Copying %@ into the wrapper…", copySource.lastPathComponent];
    dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
        NSFileManager *bfm = [[NSFileManager alloc] init];
        NSError *error = nil;
        BOOL ok;

        if ([ext isEqualToString:@"zip"] && !isDir) {
            NSTask *task = [[NSTask alloc] init];
            task.launchPath = @"/usr/bin/ditto";
            task.arguments = @[ @"-x", @"-k", source, folder ];
            [task launch];
            [task waitUntilExit];
            ok = task.terminationStatus == 0;
            /* a zip of one folder: its contents are the folder's */
            NSArray *top = [bfm contentsOfDirectoryAtPath:folder error:NULL];
            NSMutableArray *visible = [NSMutableArray array];
            for (NSString *name in top) if (![name hasPrefix:@"."] && ![name isEqualToString:@"__MACOSX"]) [visible addObject:name];
            [bfm removeItemAtPath:[folder stringByAppendingPathComponent:@"__MACOSX"] error:NULL];
            if (ok && visible.count == 1) {
                NSString *inner = [folder stringByAppendingPathComponent:visible[0]];
                BOOL innerDir = NO;
                if ([bfm fileExistsAtPath:inner isDirectory:&innerDir] && innerDir) {
                    NSString *tmp = [folder stringByAppendingString:@".unzip"];
                    [bfm moveItemAtPath:inner toPath:tmp error:NULL];
                    [bfm removeItemAtPath:folder error:NULL];
                    [bfm moveItemAtPath:tmp toPath:folder error:NULL];
                }
            }
        }
        else if (isDir || wholeFolder)
            ok = [bfm copyItemAtPath:copySource toPath:folder error:&error];
        else
            ok = [bfm createDirectoryAtPath:folder withIntermediateDirectories:YES attributes:nil error:&error]
                    && [bfm copyItemAtPath:source toPath:program error:&error];

        /* a run loop block, not the main dispatch queue: a modal alert that follows draws
           nothing when it runs inside a main queue callout */
        CFRunLoopPerformBlock(CFRunLoopGetMain(), kCFRunLoopDefaultMode, ^{
            if (!ok) {
                [[NSFileManager defaultManager] removeItemAtPath:folder error:NULL];
                self.status.stringValue = [NSString stringWithFormat:@"Could not copy %@%@", source.lastPathComponent,
                        error ? [@": " stringByAppendingString:error.localizedDescription] : @"."];
                return;
            }
            NSArray *found = program ? @[ program ] : [self programsInFolder:folder];
            [self refresh];
            if (found.count)
                [self offerChoices:[self choicesForPrograms:found without:@[]]
                            status:[NSString stringWithFormat:@"Copied %@.", source.lastPathComponent]];
            else {
                NSString *installer = [self installerInFolder:folder];
                if (installer) [self offerInstaller:installer of:source copiedTo:folder];
                else {
                    [[NSFileManager defaultManager] removeItemAtPath:folder error:NULL];
                    self.status.stringValue = [NSString stringWithFormat:@"%@ has no Windows program in it.", source.lastPathComponent];
                }
            }
        });
        CFRunLoopWakeUp(CFRunLoopGetMain());
    });
}

/* Saves the window's options; YES when the Mac driver options in the registry need applying. */
- (BOOL)saveOptions
{
    NSMutableDictionary *c = self.wrapper.config;
    c[kArgumentsKey] = self.argumentsField.stringValue ?: @"";
    c[kDebugLogKey] = @(self.debugLogBox.state == NSOnState);
    BOOL registryChanged = [c[kOptionAsAltKey] boolValue] != (self.optionAltBox.state == NSOnState) ||
                           CommandAsControl(c) != (self.commandCtrlBox.state == NSOnState) ||
                           FullScreenSpace(c) != (self.fullScreenSpaceBox.state == NSOnState);
    /* A graphics interface switch is stored once its box differs from what holds without it. */
    for (NSButton *box in self.graphicsAPIBoxes)
    {
        NSString *key = GraphicsAPIKeys()[[self.graphicsAPIBoxes indexOfObject:box]];
        if (GraphicsAPIEnabled(c, key) == (box.state == NSOnState)) continue;
        c[key] = @(box.state == NSOnState);
        registryChanged = YES;
    }
    c[kOptionAsAltKey] = @(self.optionAltBox.state == NSOnState);
    c[kCommandAsControlKey] = @(self.commandCtrlBox.state == NSOnState);
    c[kFullScreenSpaceKey] = @(self.fullScreenSpaceBox.state == NSOnState);
    c[kMsyncKey] = @(self.msyncBox.state == NSOnState);
    BOOL foldersChanged = [c[kDocumentsInSupportKey] boolValue] != (self.documentsBox.state == NSOnState);
    c[kDocumentsInSupportKey] = @(self.documentsBox.state == NSOnState);
    [self.wrapper save];
    if (foldersChanged && [self.wrapper prefixExists]) ApplyDataFolders(self.wrapper);
    return registryChanged && [self.wrapper prefixExists];
}

- (void)optionChanged:(id)sender
{
    if ([self saveOptions]) {
        Wrapper *w = self.wrapper;
        dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{ ApplyRegistryOptions(w, NO); });
    }
}

/* The wrapper is opened again, without this window, and this instance quits: the system then
   announces a new application, which is what tools that load code into every application (SIMBL)
   wait for. A program that replaced this process, after such a tool had already come and loaded
   its plugins into the window's process, would run without them. If the wrapper cannot be opened
   again, the program does replace this process. */
- (void)runProgram:(id)sender
{
    if ([self saveOptions]) ApplyRegistryOptions(self.wrapper, NO);
    [self finishIdentity];
    if (Relaunch(NO)) exit(0);
    ExecProgram(self.wrapper, @[]);
}

- (void)tool:(NSArray *)args name:(NSString *)name
{
    [self runWine:args directory:nil log:name message:[NSString stringWithFormat:@"Running %@…", name]
       waitServer:NO completion:nil];
}

- (void)winecfg:(id)sender { [self tool:@[ @"winecfg" ] name:@"Wine Configuration"]; }
- (void)regedit:(id)sender { [self tool:@[ @"regedit" ] name:@"Registry Editor"]; }
- (void)taskmgr:(id)sender { [self tool:@[ @"taskmgr" ] name:@"Task Manager"]; }
- (void)cmd:(id)sender { [self tool:@[ @"wineconsole", @"cmd" ] name:@"Command Prompt"]; }

- (void)openDriveC:(id)sender
{
    [[NSWorkspace sharedWorkspace] openFile:[self.wrapper driveCPath]];
}

- (void)showLogs:(id)sender
{
    [[NSFileManager defaultManager] createDirectoryAtPath:self.wrapper.logsPath withIntermediateDirectories:YES attributes:nil error:NULL];
    [[NSWorkspace sharedWorkspace] openFile:self.wrapper.logsPath];
}

- (void)killWine:(id)sender
{
    Wrapper *w = self.wrapper;
    dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{ KillWine(w); });
}

- (void)done:(id)sender
{
    [self optionChanged:nil];
    [self.window close];
}

- (void)windowWillClose:(NSNotification *)notification
{
    if (notification.object != self.window) return;
    [self finishIdentity];
    [NSApp terminate:nil];
}

@end

#pragma mark - Startup

/* The configuration window's menu bar: the app menu, an Edit menu, through which the text fields take
   Command-X, -C, -V and -A, and a Window menu. */
static NSMenu *SubmenuOf(NSMenu *mainMenu, NSString *title)
{
    NSMenuItem *item = [mainMenu addItemWithTitle:title action:NULL keyEquivalent:@""];
    NSMenu *menu = [[NSMenu alloc] initWithTitle:title];
    item.submenu = menu;
    return menu;
}

static void InstallMainMenu(void)
{
    NSString *name = [[NSRunningApplication currentApplication] localizedName];
    NSMenu *mainMenu = [[NSMenu alloc] init];
    NSMenu *menu;

    menu = SubmenuOf(mainMenu, name);
    [menu addItemWithTitle:[@"Hide " stringByAppendingString:name] action:@selector(hide:) keyEquivalent:@"h"];
    [[menu addItemWithTitle:@"Hide Others" action:@selector(hideOtherApplications:) keyEquivalent:@"h"]
        setKeyEquivalentModifierMask:NSCommandKeyMask | NSAlternateKeyMask];
    [menu addItemWithTitle:@"Show All" action:@selector(unhideAllApplications:) keyEquivalent:@""];
    [menu addItem:[NSMenuItem separatorItem]];
    [menu addItemWithTitle:[@"Quit " stringByAppendingString:name] action:@selector(terminate:) keyEquivalent:@"q"];

    menu = SubmenuOf(mainMenu, @"Edit");
    [menu addItemWithTitle:@"Undo" action:@selector(undo:) keyEquivalent:@"z"];
    [[menu addItemWithTitle:@"Redo" action:@selector(redo:) keyEquivalent:@"z"]
        setKeyEquivalentModifierMask:NSCommandKeyMask | NSShiftKeyMask];
    [menu addItem:[NSMenuItem separatorItem]];
    [menu addItemWithTitle:@"Cut" action:@selector(cut:) keyEquivalent:@"x"];
    [menu addItemWithTitle:@"Copy" action:@selector(copy:) keyEquivalent:@"c"];
    [menu addItemWithTitle:@"Paste" action:@selector(paste:) keyEquivalent:@"v"];
    [menu addItemWithTitle:@"Select All" action:@selector(selectAll:) keyEquivalent:@"a"];

    menu = SubmenuOf(mainMenu, @"Window");
    [menu addItemWithTitle:@"Minimize" action:@selector(performMiniaturize:) keyEquivalent:@"m"];
    [menu addItemWithTitle:@"Close" action:@selector(performClose:) keyEquivalent:@"w"];
    [menu addItem:[NSMenuItem separatorItem]];
    [menu addItemWithTitle:@"Bring All to Front" action:@selector(arrangeInFront:) keyEquivalent:@""];

    [NSApp setMainMenu:mainMenu];
    [NSApp setWindowsMenu:menu];
}

@interface AppDelegate : NSObject <NSApplicationDelegate>
@property (strong) Wrapper *wrapper;
@property (strong) ConfigController *config;
@end

@implementation AppDelegate

- (void)applicationWillFinishLaunching:(NSNotification *)notification
{
    InstallMainMenu();
}

- (void)applicationDidFinishLaunching:(NSNotification *)notification
{
    self.config = [[ConfigController alloc] init];
    self.config.wrapper = self.wrapper;
    [self.config show];
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)sender { return YES; }

@end

int main(int argc, const char *argv[])
{
    @autoreleasepool {
        if (argc == 3 && !strcmp(argv[1], kSessionWatchArgument)) return WatchSession(atoi(argv[2]));
        /* Command-line use: Wineskin --run <program args...> runs a program in this wrapper's prefix; --install
           runs it as Install Software… does, with the Windows user's folder (Wrapper.installing) and registry
           (StartWine()) in the wrapper. */
        if (argc > 2 && (!strcmp(argv[1], "--run") || !strcmp(argv[1], "--install"))) {
            Wrapper *w = [[Wrapper alloc] init];
            w.installing = !strcmp(argv[1], "--install");
            NSMutableArray *args = [NSMutableArray array];
            for (int i = 2; i < argc; i++) [args addObject:@(argv[i])];
            if ([w prefixExists]) ApplyDataFolders(w);
            NSTask *task = [[NSTask alloc] init];
            task.launchPath = [w wineBinary];
            task.arguments = args;
            NSMutableDictionary *env = [[w environment] mutableCopy];
            if (w.installing) env[@"WINESKIN_WRAPPER_REGISTRY"] = @"1";
            task.environment = env;
            [task launch];
            [task waitUntilExit];
            return task.terminationStatus;
        }
        /* Wineskin --create-prefix makes the wrapper's Windows environment without showing anything:
           the build does this, so that a new wrapper opens ready. */
        if (argc > 1 && !strcmp(argv[1], "--create-prefix")) {
            Wrapper *w = [[Wrapper alloc] init];
            if ([w prefixExists]) return 0;
            keepUserFolderInPrefix = YES;
            [[NSFileManager defaultManager] createDirectoryAtPath:w.logsPath withIntermediateDirectories:YES attributes:nil error:NULL];
            NSTask *task = StartWine(w, @[ @"wineboot", @"--init" ], nil, @"Prefix Creation");
            [task waitUntilExit];
            WaitForWineserver(w);
            if (![w prefixExists]) return 1;
            KeepDesktopInPrefix(w);
            w.config[kRetinaModeKey] = @(MainDisplayIsRetina());
            [w save];
            ApplyRegistryOptions(w, YES);
            WaitForWineserver(w);
            return 0;
        }
        BOOL commandHeld = (CGEventSourceFlagsState(kCGEventSourceStateCombinedSessionState) & kCGEventFlagMaskCommand) != 0;
        for (int i = 1; i < argc; i++)
            if (!strcmp(argv[i], kConfigureArgument.UTF8String)) commandHeld = YES;
        Wrapper *wrapper = [[Wrapper alloc] init];
        BOOL configChanged;
        IdentityChange change = UpdateIdentity(wrapper.config, &configChanged);
        if (configChanged) [wrapper save];
        if (change == IdentityIdentifierChanged)
            AskToOpenAgain();
        if (change == IdentityNameChanged && Relaunch(commandHeld))
            return 0;

        if (!commandHeld && [wrapper canRun])
            ExecProgram(wrapper, @[]);

        signal(SIGPIPE, SIG_IGN);
        NSApplication *app = [NSApplication sharedApplication];
        AppDelegate *delegate = [[AppDelegate alloc] init];
        delegate.wrapper = wrapper;
        app.delegate = delegate;
        [app run];
    }
    return 0;
}
