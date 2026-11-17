/*
 * App profiles: settings for one program, applied when the wrapper starts it.
 *
 * A profile is for behaviour that is inherently about one program, where nothing general makes sense;
 * never for working around a bug, which is fixed in Wine. Profiles are data shipped with the engine
 * (Engine/share/wineskin/profiles/<name>.plist, from WineskinSupport/profiles), so a wrapper carries the
 * profiles of its own engine. A wrapper's Wineskin.plist may turn shipped profiles off (DisabledProfiles:
 * their names) and hold profiles of its own in the same format (LocalProfiles).
 *
 * A profile is a dictionary:
 *   Name                   its name (required)
 *   Purpose, WhyNotGeneric, DeleteWhen, Test      what it is for, why nothing general does it, when it
 *                          can go, and the test that shows it is still needed (all required: a profile
 *                          without them is not applied)
 *   Match                  Executable (file name, case-insensitive; required), ProductVersionMin and
 *                          ProductVersionMax (the version resource's product version, inclusive, "1.2.3"),
 *                          SHA256 (of the executable, hex)
 *   Environment            variables to set ("" removes one)
 *   DllOverrides           added to WINEDLLOVERRIDES ("name=n,b;...")
 *   Arguments              arguments after the program's own
 *   Integrations           Mac integrations to turn on or off by name (ElectronMenu, QtMenu, GtkMenu):
 *                          WINESKIN_INTEGRATION_<NAME> = 1 or 0 for winemac
 * A profile with any other key is not applied: what the launcher does not know how to apply could leave
 * the program half set up. Each profile that applies, or is left out, says so in the run's log.
 *
 * Copyright 2026 WFH Wineskin
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#import <Foundation/Foundation.h>
#import <CommonCrypto/CommonDigest.h>
#import "profiles.h"

static NSString *const kDisabledProfilesKey = @"DisabledProfiles";
static NSString *const kLocalProfilesKey = @"LocalProfiles";

/* The product version in a PE file's version resource (VS_FIXEDFILEINFO), as four numbers; NO when it
   has none. */
static BOOL ProductVersion(NSData *file, uint32_t version[4])
{
    const uint8_t *b = file.bytes;
    NSUInteger len = file.length;

#define RD16(o) ((o) + 2 <= len ? (uint32_t)(b[o] | b[(o) + 1] << 8) : 0)
#define RD32(o) ((o) + 4 <= len ? (uint32_t)b[o] | (uint32_t)b[(o) + 1] << 8 | (uint32_t)b[(o) + 2] << 16 | (uint32_t)b[(o) + 3] << 24 : 0)

    if (len < 0x40 || RD16(0) != 0x5a4d) return NO;
    NSUInteger pe = RD32(0x3c);
    if (RD32(pe) != 0x4550) return NO;
    NSUInteger sectionCount = RD16(pe + 6), optional = pe + 24, sections = optional + RD16(pe + 20);
    uint32_t magic = RD16(optional);
    uint32_t resourceRVA = RD32(optional + (magic == 0x20b ? 112 : 96) + 2 * 8);
    if (!resourceRVA) return NO;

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
    if (!root) return NO;
    /* the first entry of a resource directory, or the one with the id */
    NSUInteger (^entry)(NSUInteger, uint32_t) = ^NSUInteger(NSUInteger dir, uint32_t wanted) {
        NSUInteger count = RD16(dir + 12) + RD16(dir + 14);
        for (NSUInteger i = 0; i < count; i++)
        {
            NSUInteger e = dir + 16 + i * 8;
            if (!wanted || RD32(e) == wanted) return root + (RD32(e + 4) & 0x7fffffff);
        }
        return 0;
    };
    NSUInteger dir = entry(root, 16 /* RT_VERSION */);
    if (dir) dir = entry(dir, 0);
    if (dir) dir = entry(dir, 0);
    if (!dir) return NO;
    NSUInteger data = offsetOfRVA(RD32(dir)), size = RD32(dir + 4);
    if (!data || data + size > len || size < 92) return NO;
    /* VS_VERSIONINFO: header, L"VS_VERSION_INFO", padding to 4, then VS_FIXEDFILEINFO */
    NSUInteger fixed = (data + 6 + 32 + 3) & ~(NSUInteger)3;
    if (RD32(fixed) != 0xfeef04bd) return NO;
    version[0] = RD32(fixed + 16) >> 16;
    version[1] = RD32(fixed + 16) & 0xffff;
    version[2] = RD32(fixed + 20) >> 16;
    version[3] = RD32(fixed + 20) & 0xffff;
    return YES;
#undef RD16
#undef RD32
}

/* -1, 0 or 1 as a version compares with "a.b.c.d" (missing parts are 0) */
static int CompareVersion(const uint32_t version[4], NSString *string)
{
    NSArray *parts = [string componentsSeparatedByString:@"."];
    for (NSUInteger i = 0; i < 4; i++)
    {
        uint32_t other = i < parts.count ? (uint32_t)[parts[i] longLongValue] : 0;
        if (version[i] != other) return version[i] < other ? -1 : 1;
    }
    return 0;
}

static NSString *SHA256Hex(NSData *data)
{
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    NSMutableString *hex = [NSMutableString string];
    CC_SHA256(data.bytes, (CC_LONG)data.length, digest);
    for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; i++) [hex appendFormat:@"%02x", digest[i]];
    return hex;
}

/* Why a profile can't be applied, or nil */
static NSString *ProfileProblem(NSDictionary *profile)
{
    static NSSet *known;
    if (!known)
        known = [NSSet setWithArray:@[ @"Name", @"Purpose", @"WhyNotGeneric", @"DeleteWhen", @"Test", @"Match",
                                       @"Environment", @"DllOverrides", @"Arguments", @"Integrations" ]];
    for (NSString *key in @[ @"Name", @"Purpose", @"WhyNotGeneric", @"DeleteWhen", @"Test" ])
        if (![profile[key] isKindOfClass:[NSString class]] || ![profile[key] length])
            return [NSString stringWithFormat:@"no %@", key];
    if (![profile[@"Match"] isKindOfClass:[NSDictionary class]] || ![profile[@"Match"][@"Executable"] length])
        return @"no Match Executable";
    for (NSString *key in profile)
        if (![known containsObject:key]) return [NSString stringWithFormat:@"unknown key %@", key];
    if (profile[@"Environment"] && ![profile[@"Environment"] isKindOfClass:[NSDictionary class]]) return @"Environment is not a dictionary";
    if (profile[@"DllOverrides"] && ![profile[@"DllOverrides"] isKindOfClass:[NSString class]]) return @"DllOverrides is not a string";
    if (profile[@"Arguments"] && ![profile[@"Arguments"] isKindOfClass:[NSArray class]]) return @"Arguments is not a list";
    if (profile[@"Integrations"] && ![profile[@"Integrations"] isKindOfClass:[NSDictionary class]]) return @"Integrations is not a dictionary";
    return nil;
}

static BOOL ProfileMatches(NSDictionary *match, NSString *program, NSData **file)
{
    if ([[program lastPathComponent] caseInsensitiveCompare:match[@"Executable"]] != NSOrderedSame) return NO;
    if (!match[@"ProductVersionMin"] && !match[@"ProductVersionMax"] && !match[@"SHA256"]) return YES;
    if (!*file) *file = [NSData dataWithContentsOfFile:program options:NSDataReadingMappedIfSafe error:NULL];
    if (!*file) return NO;
    if (match[@"ProductVersionMin"] || match[@"ProductVersionMax"])
    {
        uint32_t version[4];
        if (!ProductVersion(*file, version)) return NO;
        if (match[@"ProductVersionMin"] && CompareVersion(version, match[@"ProductVersionMin"]) < 0) return NO;
        if (match[@"ProductVersionMax"] && CompareVersion(version, match[@"ProductVersionMax"]) > 0) return NO;
    }
    if (match[@"SHA256"] && [SHA256Hex(*file) caseInsensitiveCompare:match[@"SHA256"]] != NSOrderedSame) return NO;
    return YES;
}

NSArray *ApplyProfiles(NSString *enginePath, NSDictionary *config, NSString *program, NSMutableDictionary *env,
                       NSMutableArray *arguments, NSMutableArray *log)
{
    NSString *folder = [enginePath stringByAppendingPathComponent:@"share/wineskin/profiles"];
    NSMutableArray *profiles = [NSMutableArray array], *applied = [NSMutableArray array];
    NSArray *disabled = [config[kDisabledProfilesKey] isKindOfClass:[NSArray class]] ? config[kDisabledProfilesKey] : @[];
    NSData *file = nil;

    for (NSString *name in [[[NSFileManager defaultManager] contentsOfDirectoryAtPath:folder error:NULL]
                               sortedArrayUsingSelector:@selector(compare:)])
    {
        NSDictionary *profile;
        if (![[name pathExtension] isEqualToString:@"plist"]) continue;
        if ((profile = [NSDictionary dictionaryWithContentsOfFile:[folder stringByAppendingPathComponent:name]]))
            [profiles addObject:profile];
        else
            [log addObject:[NSString stringWithFormat:@"profile file %@ can't be read; not applied", name]];
    }
    if ([config[kLocalProfilesKey] isKindOfClass:[NSArray class]])
        for (id profile in config[kLocalProfilesKey])
            if ([profile isKindOfClass:[NSDictionary class]]) [profiles addObject:profile];

    for (NSDictionary *profile in profiles)
    {
        NSString *problem = ProfileProblem(profile), *name = profile[@"Name"];

        if (problem)
        {
            [log addObject:[NSString stringWithFormat:@"profile %@ is not applied: %@", name ?: @"(no name)", problem]];
            continue;
        }
        if (!ProfileMatches(profile[@"Match"], program, &file)) continue;
        if ([disabled containsObject:name])
        {
            [log addObject:[NSString stringWithFormat:@"profile %@ matches but this wrapper turns it off", name]];
            continue;
        }

        for (NSString *key in profile[@"Environment"])
        {
            NSString *value = [profile[@"Environment"][key] description];
            if (value.length) env[key] = value;
            else [env removeObjectForKey:key];
        }
        if ([profile[@"DllOverrides"] length])
            env[@"WINEDLLOVERRIDES"] = [env[@"WINEDLLOVERRIDES"] length]
                ? [NSString stringWithFormat:@"%@;%@", env[@"WINEDLLOVERRIDES"], profile[@"DllOverrides"]]
                : profile[@"DllOverrides"];
        for (id argument in profile[@"Arguments"]) [arguments addObject:[argument description]];
        for (NSString *integration in profile[@"Integrations"])
            env[[@"WINESKIN_INTEGRATION_" stringByAppendingString:[integration uppercaseString]]] =
                [profile[@"Integrations"][integration] boolValue] ? @"1" : @"0";

        [log addObject:[NSString stringWithFormat:@"profile %@ applies: %@", name, profile[@"Purpose"]]];
        [applied addObject:name];
    }
    return applied;
}
