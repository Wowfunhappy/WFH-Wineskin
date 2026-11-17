/*
 * App profiles (profiles.m)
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

/* Applies the profiles that match the program (its Unix path) to the environment and the arguments that
   follow the program's own, and adds what it did to the log lines; returns the names of the profiles
   applied. */
NSArray *ApplyProfiles(NSString *enginePath, NSDictionary *config, NSString *program, NSMutableDictionary *env,
                       NSMutableArray *arguments, NSMutableArray *log);
