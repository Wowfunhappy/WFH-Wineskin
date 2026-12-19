#import "shortcuts.h"
#include <ctype.h>
#include <wctype.h>

@implementation Choice

+ (Choice *)choiceWithProgram:(NSString *)path
{
    Choice *choice = [[Choice alloc] init];
    choice.name = path.lastPathComponent;
    choice.program = path;
    return choice;
}

- (BOOL)isLink { return IsProgramLink(self.program); }

/* Two are the same when they open the same thing. */
- (BOOL)isEqual:(id)other
{
    Choice *o = other;
    return [other isKindOfClass:[Choice class]] && [self.program caseInsensitiveCompare:o.program] == NSOrderedSame &&
           [self.arguments ?: @"" isEqualToString:o.arguments ?: @""];
}

- (NSUInteger)hash { return self.program.lowercaseString.hash; }

@end

BOOL IsProgramLink(NSString *string)
{
    NSRange colon = [string rangeOfString:@":"];
    NSCharacterSet *others = [[NSCharacterSet characterSetWithCharactersInString:
        @"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789+-."] invertedSet];

    /* a scheme has more than one letter: one is a drive */
    return colon.location != NSNotFound && colon.location > 1 &&
           [[string substringToIndex:colon.location] rangeOfCharacterFromSet:others].location == NSNotFound;
}

/* The short name Wine gives a file whose name isn't one (hash_short_file_name() in dlls/ntdll/unix/file.c). */
static NSString *ShortName(NSString *name)
{
    static const char hashChars[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ012345";
    NSString *composed = [name precomposedStringWithCanonicalMapping];
    NSMutableString *shortName = [NSMutableString string];
    NSUInteger length = composed.length, start = 0, i;
    NSInteger extension = -1;
    unsigned short hash = 0xbeef;
    unichar (^at)(NSUInteger) = ^unichar(NSUInteger n) { return [composed characterAtIndex:n]; };
    NSString *(^legal)(unichar) = ^NSString *(unichar c) {
        return c <= 0x20 || c >= 0x7f || strchr("*?<>|\"+=,;[] ~.", c) ? @"_" : [NSString stringWithCharacters:&c length:1];
    };

    if (!length) return name;
    for (i = 0; i < length; i++)
        hash = (hash << 3) ^ (hash >> 5) ^ (unsigned short)towlower(at(i)) ^ (i + 1 < length ? (unsigned short)(towlower(at(i + 1)) << 8) : 0);
    while (start < length && at(start) == '.') start++;
    for (i = start + 1; i + 1 < length; i++) if (at(i) == '.') extension = i;
    for (i = 0; i < length && (NSInteger)i != extension && shortName.length < 4; i++)
        if (at(i) != '.') [shortName appendString:legal(at(i))];
    while (shortName.length < 5) [shortName appendString:@"~"];
    [shortName appendFormat:@"%c%c%c", hashChars[(hash >> 10) & 0x1f], hashChars[(hash >> 5) & 0x1f], hashChars[hash & 0x1f]];
    if (extension >= 0)
    {
        [shortName appendString:@"."];
        for (i = extension + 1; i < length && i <= (NSUInteger)extension + 3; i++) [shortName appendString:legal(at(i))];
    }
    return shortName;
}

/* The path of an item of a folder by its Windows name; nil when there is none. */
static NSString *ItemOfFolder(NSString *folder, NSString *name)
{
    NSFileManager *fm = [NSFileManager defaultManager];
    NSString *path = [folder stringByAppendingPathComponent:name];

    if ([fm fileExistsAtPath:path]) return path;
    for (NSString *item in [fm contentsOfDirectoryAtPath:folder error:NULL])
        if ([item caseInsensitiveCompare:name] == NSOrderedSame ||
            ([name rangeOfString:@"~"].location != NSNotFound && [ShortName(item) caseInsensitiveCompare:name] == NSOrderedSame))
            return [folder stringByAppendingPathComponent:item];
    return nil;
}

static NSString *PathBelow(NSString *folder, NSArray *names)
{
    for (NSString *name in names)
    {
        if (!name.length || [name isEqualToString:@"."]) continue;
        if ([name isEqualToString:@".."]) return nil;
        if (!(folder = ItemOfFolder(folder, name))) return nil;
    }
    return folder;
}

NSString *UnixPathOfWindowsPath(NSString *driveC, NSString *userFolder, NSString *windowsPath)
{
    static NSString *const user = @"c:/users/wineskin/";
    NSString *path = [windowsPath stringByReplacingOccurrencesOfString:@"\\" withString:@"/"], *found;

    if (path.length < 3 || ![[path substringToIndex:3].lowercaseString isEqualToString:@"c:/"]) return nil;
    if (userFolder && path.length > user.length && [[path substringToIndex:user.length].lowercaseString isEqualToString:user] &&
        (found = PathBelow(userFolder, [[path substringFromIndex:user.length] componentsSeparatedByString:@"/"])))
        return found;
    return PathBelow(driveC, [[path substringFromIndex:3] componentsSeparatedByString:@"/"]);
}

/* The fields of a shell link file ([MS-SHLLINK]): "target", "relative", "directory", "arguments" and "icon". */
static NSDictionary *ReadShellLink(NSData *data)
{
    const uint8_t *b = data.bytes;
    NSUInteger length = data.length, o = 76;
    NSMutableDictionary *fields = [NSMutableDictionary dictionary];
    uint32_t (^rd32)(NSUInteger) = ^uint32_t(NSUInteger at) { return at + 4 <= length ? OSReadLittleInt32(b, at) : 0; };
    uint16_t (^rd16)(NSUInteger) = ^uint16_t(NSUInteger at) { return at + 2 <= length ? OSReadLittleInt16(b, at) : 0; };
    NSString *(^ansi)(NSUInteger) = ^NSString *(NSUInteger at) {
        NSUInteger end = at;
        while (end < length && b[end]) end++;
        return end < length ? [[NSString alloc] initWithBytes:b + at length:end - at encoding:NSWindowsCP1252StringEncoding] : nil;
    };
    NSString *(^wide)(NSUInteger) = ^NSString *(NSUInteger at) {
        NSUInteger end = at;
        while (end + 2 <= length && rd16(end)) end += 2;
        return end + 2 <= length ? [[NSString alloc] initWithBytes:b + at length:end - at encoding:NSUTF16LittleEndianStringEncoding] : nil;
    };

    if (length < 76 || rd32(0) != 76) return nil;
    uint32_t flags = rd32(20);
    if (flags & 1) o += 2 + rd16(o);  /* the item id list */
    if (flags & 2)
    {
        uint32_t size = rd32(o), header = rd32(o + 4), kind = rd32(o + 8);
        if (size < 28 || o + size > length) return nil;
        if (kind & 1)  /* on a drive of its own, not of the network */
        {
            BOOL unicode = header >= 36 && rd32(o + 28);
            NSString *base = unicode ? wide(o + rd32(o + 28)) : ansi(o + rd32(o + 16));
            NSString *suffix = unicode && rd32(o + 32) ? wide(o + rd32(o + 32)) : ansi(o + rd32(o + 24));
            if (base) fields[@"target"] = suffix.length ? [base stringByAppendingString:suffix] : base;
        }
        o += size;
    }
    NSArray *names = @[ @"name", @"relative", @"directory", @"arguments", @"icon" ];
    for (NSUInteger i = 0; i < names.count; i++)
    {
        if (!(flags & (4 << i))) continue;
        NSUInteger count = rd16(o), bytes = flags & 0x80 ? count * 2 : count;
        if (o + 2 + bytes > length) return nil;
        NSString *value = [[NSString alloc] initWithBytes:b + o + 2 length:bytes encoding:
                           flags & 0x80 ? NSUTF16LittleEndianStringEncoding : NSWindowsCP1252StringEncoding];
        value = [value stringByTrimmingCharactersInSet:[NSCharacterSet characterSetWithRange:NSMakeRange(0, 0x21)]];
        if (value.length) fields[names[i]] = value;
        o += 2 + bytes;
    }
    return fields;
}

/* The values of the [InternetShortcut] section of a .url file, by their names in lower case. */
static NSDictionary *ReadInternetShortcut(NSData *data)
{
    NSString *text = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding]
                     ?: [[NSString alloc] initWithData:data encoding:NSWindowsCP1252StringEncoding];
    NSMutableDictionary *values = [NSMutableDictionary dictionary];
    BOOL inSection = NO;

    for (NSString *raw in [text componentsSeparatedByCharactersInSet:[NSCharacterSet newlineCharacterSet]])
    {
        NSString *line = [raw stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
        NSRange equals = [line rangeOfString:@"="];
        if ([line hasPrefix:@"["]) inSection = [line caseInsensitiveCompare:@"[InternetShortcut]"] == NSOrderedSame;
        else if (inSection && equals.location != NSNotFound)
            values[[line substringToIndex:equals.location].lowercaseString] = [line substringFromIndex:NSMaxRange(equals)];
    }
    return values;
}

static BOOL IsIconFile(NSString *path) { return [path.pathExtension.lowercaseString isEqualToString:@"ico"]; }

Choice *ReadShortcut(NSString *file, NSString *driveC, NSString *userFolder)
{
    NSString *extension = file.pathExtension.lowercaseString;
    NSData *data = [NSData dataWithContentsOfFile:file];
    Choice *choice = [[Choice alloc] init];

    choice.name = [file.lastPathComponent stringByDeletingPathExtension];
    if (!data) return nil;
    if ([extension isEqualToString:@"url"])
    {
        NSDictionary *values = ReadInternetShortcut(data);
        NSString *link = values[@"url"], *icon = values[@"iconfile"];

        if (!link || !IsProgramLink(link)) return nil;
        /* a page or a file, which opens on the Mac */
        for (NSString *scheme in @[ @"http:", @"https:", @"ftp:", @"file:", @"mailto:" ])
            if ([link.lowercaseString hasPrefix:scheme]) return nil;
        choice.program = link;
        if (icon && (icon = UnixPathOfWindowsPath(driveC, userFolder, icon)) && IsIconFile(icon)) choice.icon = icon;
        return choice;
    }

    NSDictionary *fields = ReadShellLink(data);
    NSString *target = fields[@"target"] ? UnixPathOfWindowsPath(driveC, userFolder, fields[@"target"]) : nil;
    if (!target && fields[@"relative"])
    {
        NSString *relative = [fields[@"relative"] stringByReplacingOccurrencesOfString:@"\\" withString:@"/"];
        NSString *path = [[[file stringByDeletingLastPathComponent] stringByAppendingPathComponent:relative] stringByStandardizingPath];
        if ([[NSFileManager defaultManager] fileExistsAtPath:path]) target = path;
    }
    if (!target || ![@[ @"exe", @"bat", @"cmd", @"com" ] containsObject:target.pathExtension.lowercaseString]) return nil;
    if ([target.lowercaseString hasPrefix:[driveC stringByAppendingString:@"/windows/"].lowercaseString]) return nil;
    for (NSString *name in @[ choice.name.lowercaseString, target.lastPathComponent.lowercaseString ])
        if ([name hasPrefix:@"unins"] || [name hasSuffix:@"uninstall"] || [name hasSuffix:@"uninstall.exe"]) return nil;
    choice.program = target;
    choice.arguments = fields[@"arguments"];
    NSString *directory = fields[@"directory"] ? UnixPathOfWindowsPath(driveC, userFolder, fields[@"directory"]) : nil;
    if (directory && ![directory isEqualToString:[target stringByDeletingLastPathComponent]]) choice.directory = directory;
    NSString *icon = fields[@"icon"] ? UnixPathOfWindowsPath(driveC, userFolder, fields[@"icon"]) : nil;
    if (icon && IsIconFile(icon)) choice.icon = icon;
    return choice;
}

NSArray *ShortcutChoices(NSString *driveC, NSString *userFolder)
{
    static NSString *const startMenu = @"AppData/Roaming/Microsoft/Windows/Start Menu";
    NSFileManager *fm = [NSFileManager defaultManager];
    NSString *user = [driveC stringByAppendingPathComponent:@"users/Wineskin"];
    NSMutableArray *folders = [NSMutableArray array], *choices = [NSMutableArray array];

    for (NSString *home in userFolder ? @[ userFolder, user ] : @[ user ])
        for (NSString *folder in @[ @"Desktop", startMenu ]) [folders addObject:[home stringByAppendingPathComponent:folder]];
    [folders addObject:[driveC stringByAppendingPathComponent:@"users/Public/Desktop"]];
    [folders addObject:[driveC stringByAppendingPathComponent:@"ProgramData/Microsoft/Windows/Start Menu"]];
    for (NSString *folder in folders)
        for (NSString *item in [fm enumeratorAtPath:folder])
        {
            if (![@[ @"lnk", @"url" ] containsObject:item.pathExtension.lowercaseString]) continue;
            Choice *choice = ReadShortcut([folder stringByAppendingPathComponent:item], driveC, userFolder);
            if (!choice || [choices containsObject:choice]) continue;
            /* the desktop's and the Start menu's of one program can differ in an argument that says which was used */
            BOOL same = NO;
            for (Choice *other in choices)
                if ([other.name isEqualToString:choice.name] && [other.program isEqualToString:choice.program]) same = YES;
            if (!same) [choices addObject:choice];
        }
    [choices sortUsingComparator:^NSComparisonResult(Choice *a, Choice *b) { return [a.name localizedStandardCompare:b.name]; }];
    return choices;
}
