/*
 * Server main function
 *
 * Copyright (C) 1998 Alexandre Julliard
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

#include "config.h"

#include <assert.h>
#include <ctype.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/time.h>
#include <unistd.h>
#ifdef HAVE_SYS_RESOURCE_H
# include <sys/resource.h>
#endif
#ifdef HAVE_SYS_SYSCTL_H
# include <sys/sysctl.h>
#endif

#include "object.h"
#include "file.h"
#include "thread.h"
#include "request.h"
#include "unicode.h"

/* command-line options */
int debug_level = 0;
int foreground = 0;
timeout_t master_socket_timeout = 3 * -TICKS_PER_SEC;  /* master socket timeout, default is 3 seconds */
const char *server_argv0;

/* parse-line args */

static void usage( FILE *fh )
{
    fprintf(fh, "Usage: %s [options]\n\n", server_argv0);
    fprintf(fh, "Options:\n");
    fprintf(fh, "   -d[n], --debug[=n]       set debug level to n or +1 if n not specified\n");
    fprintf(fh, "   -f,    --foreground      remain in the foreground for debugging\n");
    fprintf(fh, "   -h,    --help            display this help message\n");
    fprintf(fh, "   -k[n], --kill[=n]        kill the current wineserver, optionally with signal n\n");
    fprintf(fh, "   -p[n], --persistent[=n]  make server persistent, optionally for n seconds\n");
    fprintf(fh, "   -v,    --version         display version information and exit\n");
    fprintf(fh, "   -w,    --wait            wait until the current wineserver terminates\n");
    fprintf(fh, "\n");
}

static void option_callback( int optc, char *optarg )
{
    int ret;

    switch (optc)
    {
    case 'd':
        if (optarg && isdigit(*optarg))
            debug_level = atoi( optarg );
        else
            debug_level++;
        break;
    case 'f':
        foreground = 1;
        break;
    case 'h':
        usage(stdout);
        exit(0);
        break;
    case 'k':
        if (optarg && isdigit(*optarg))
            ret = kill_lock_owner( atoi( optarg ) );
        else
            ret = kill_lock_owner(-1);
        exit( !ret );
    case 'p':
        if (optarg && isdigit(*optarg))
            master_socket_timeout = (timeout_t)atoi( optarg ) * -TICKS_PER_SEC;
        else
            master_socket_timeout = TIMEOUT_INFINITE;
        break;
    case 'v':
        fprintf( stderr, "%s\n", PACKAGE_STRING );
        exit(0);
    case 'w':
        wait_for_lock();
        exit(0);
    }
}

/* command-line option parsing */
/* partly based on the GLibc getopt() implementation */

static struct long_option
{
    const char *name;
    int has_arg;
    int val;
} long_options[] =
{
    {"debug",       2, 'd'},
    {"foreground",  0, 'f'},
    {"help",        0, 'h'},
    {"kill",        2, 'k'},
    {"persistent",  2, 'p'},
    {"version",     0, 'v'},
    {"wait",        0, 'w'},
    { NULL }
};

static void parse_options( int argc, char **argv, const char *short_opts,
                           const struct long_option *long_opts, void (*callback)( int, char* ) )
{
    const char *flag;
    char *start, *end;
    int i;

    for (i = 1; i < argc; i++)
    {
        if (argv[i][0] != '-' || !argv[i][1])  /* not an option */
            continue;
        if (!strcmp( argv[i], "--" ))
            break;
        start = argv[i] + 1 + (argv[i][1] == '-');

        if (argv[i][1] == '-')
        {
            /* handle long option */
            const struct long_option *opt, *found = NULL;
            int count = 0;

            if (!(end = strchr( start, '=' ))) end = start + strlen(start);
            for (opt = long_opts; opt && opt->name; opt++)
            {
                if (strncmp( opt->name, start, end - start )) continue;
                if (!opt->name[end - start])  /* exact match */
                {
                    found = opt;
                    count = 1;
                    break;
                }
                if (!found)
                {
                    found = opt;
                    count++;
                }
                else if (found->has_arg != opt->has_arg || found->val != opt->val)
                {
                    count++;
                }
            }

            if (count > 1) goto error;

            if (found)
            {
                if (*end)
                {
                    if (!found->has_arg) goto error;
                    end++;  /* skip '=' */
                }
                else if (found->has_arg == 1)
                {
                    if (i == argc - 1) goto error;
                    end = argv[++i];
                }
                else end = NULL;

                callback( found->val, end );
                continue;
            }
            goto error;
        }

        /* handle short option */
        for ( ; *start; start++)
        {
            if (!(flag = strchr( short_opts, *start ))) goto error;
            if (flag[1] == ':')
            {
                end = start + 1;
                if (!*end) end = NULL;
                if (flag[2] != ':' && !end)
                {
                    if (i == argc - 1) goto error;
                    end = argv[++i];
                }
                callback( *start, end );
                break;
            }
            callback( *start, NULL );
        }
    }
    return;

error:
    usage( stderr );
    exit(1);
}

static void sigterm_handler( int signum )
{
    exit(1);  /* make sure atexit functions get called */
}

static void init_limits(void)
{
#ifdef RLIMIT_NOFILE
    struct rlimit rlimit;

    if (!getrlimit( RLIMIT_NOFILE, &rlimit ))
    {
        rlimit.rlim_cur = rlimit.rlim_max;
        if (!setrlimit( RLIMIT_NOFILE, &rlimit )) return;
#ifdef __APPLE__
        {
            /* macOS before Big Sur fails if rlim_max is larger than maxfilesperproc */
            unsigned int nlimit = 0;
            size_t size = sizeof(nlimit);
            sysctlbyname("kern.maxfilesperproc", &nlimit, &size, NULL, 0);
            rlimit.rlim_cur = max( nlimit, OPEN_MAX );
            setrlimit( RLIMIT_NOFILE, &rlimit );
        }
#endif
    }
#endif
}

/* WINESKIN: the engine's files are stored compressed, and ntdll keeps what it unpacks in a store that
 * all of the user's wrappers share (~/Library/Caches/Wineskin/Files; "packed files" in
 * dlls/ntdll/unix/file.c); the wrapper's launcher unpacks the engine's Mac libraries into folders of
 * ~/Library/Caches/Wineskin/Libraries (UnpackedLibraries() in WineskinSupport/wrapper/src/main.m).
 * When the last program of a prefix has quit and the server ends (close_socket_timeout() in request.c),
 * the files there that nothing has read for 7 days are removed, and the folders of Libraries left empty;
 * ntdll and the launcher unpack a file again when it is needed. The removal runs on its own and is not
 * waited for. */
void prune_unpacked_files(void)
{
#ifdef __APPLE__
    const char *home = getenv( "HOME" );
    char *store, *libraries;
    int fd;

    if (!home) return;
    if (asprintf( &store, "%s/Library/Caches/Wineskin/Files", home ) == -1) return;
    if (asprintf( &libraries, "%s/Library/Caches/Wineskin/Libraries", home ) == -1)
    {
        free( store );
        return;
    }
    if ((!access( store, F_OK ) || !access( libraries, F_OK )) && !fork())
    {
        setsid();
        for (fd = getdtablesize() - 1; fd >= 0; fd--) close( fd );
        if (open( "/dev/null", O_RDWR ) == 0) { dup2( 0, 1 ); dup2( 0, 2 ); }
        /* find goes on past a folder that isn't there; -delete visits a folder after its files, so a folder
         * of Libraries that their removal empties goes too. */
        execl( "/usr/bin/find", "find", store, libraries, "(", "-type", "f", "-atime", "+7", "-delete", ")",
               "-o", "(", "-type", "d", "-empty", "-path", "*/Libraries/*", "-delete", ")", (char *)NULL );
        _exit(1);
    }
    free( libraries );
    free( store );
#endif
}

/* WINESKIN: a wrapper holds nothing of the person who runs it: its Windows user is "Wineskin", with
 * its folder in that person's ~/Library/Application Support ("the folder of a wrapper's Windows user"
 * in dlls/ntdll/unix/file.c). win32u lists the fonts it finds in the registry at every start, with their
 * files: the ones in the person's ~/Library/Fonts, and the engine's own when the wrapper is kept in a
 * home folder. When the server ends, the values that name a font file below the home folder go from the
 * saved registry. */
#ifdef __APPLE__
/* Rewrites a saved registry file without the values that name a font file below the home folder
 * ("Z:\\Users\\<name>\\...\\x.ttf"). */
static int is_home_font( const char *line, const char *home, size_t home_len )
{
    static const char * const extensions[] = { ".ttf\"", ".ttc\"", ".otf\"", ".fon\"", ".dfont\"" };
    const char *value = line[0] == '"' ? strstr( line, "\"=\"" ) : NULL;
    size_t len, i;

    if (!value || strncmp( value + 3, home, home_len )) return 0;
    len = strlen( value );
    while (len && (value[len - 1] == '\n' || value[len - 1] == '\r')) len--;
    for (i = 0; i < ARRAY_SIZE(extensions); i++)
    {
        size_t ext_len = strlen( extensions[i] );
        if (len > ext_len && !strncasecmp( value + len - ext_len, extensions[i], ext_len )) return 1;
    }
    return 0;
}

static void remove_home_fonts( const char *prefix, const char *name, const char *fonts, size_t fonts_len )
{
    char *path = NULL, *tmp = NULL, *line = NULL;
    FILE *in = NULL, *out = NULL;
    size_t size = 0;
    ssize_t len;
    int found = 0;

    if (asprintf( &path, "%s/%s", prefix, name ) == -1) return;
    if (asprintf( &tmp, "%s.tmp-fonts", path ) == -1) goto done;
    if (!(in = fopen( path, "r" ))) goto done;
    while (!found && (len = getline( &line, &size, in )) > 0) found = is_home_font( line, fonts, fonts_len );
    if (!found || !(out = fopen( tmp, "w" ))) goto done;
    rewind( in );
    while ((len = getline( &line, &size, in )) > 0)
        if (!is_home_font( line, fonts, fonts_len )) fwrite( line, 1, len, out );
    found = !ferror( in ) && !ferror( out );
    if (fclose( out )) found = 0;
    out = NULL;
    if (found) rename( tmp, path );
    else unlink( tmp );

done:
    if (in) fclose( in );
    if (out) fclose( out );
    free( line );
    free( path );
    free( tmp );
}
#endif

void remove_home_font_values(void)
{
#ifdef __APPLE__
    const char *prefix = getenv( "WINEPREFIX" ), *home = getenv( "HOME" );
    char *fonts, *p;
    size_t i, len;

    /* "Z:" and the home folder as a saved registry file spells it, each separator two backslashes */
    if (!prefix || !home || home[0] != '/') return;
    len = strlen( home );
    if (!(fonts = malloc( 2 + 2 * len + sizeof("\\\\Library\\\\Fonts\\\\") ))) return;
    p = fonts;
    *p++ = 'Z';
    *p++ = ':';
    for (i = 0; i < len; i++)
    {
        if (home[i] == '/') { *p++ = '\\'; *p++ = '\\'; }
        else *p++ = home[i];
    }
    strcpy( p, "\\\\" );
    remove_home_fonts( prefix, "system.reg", fonts, strlen( fonts ) );
    remove_home_fonts( prefix, "user.reg", fonts, strlen( fonts ) );
    free( fonts );
#endif
}

int main( int argc, char *argv[] )
{
    setvbuf( stderr, NULL, _IOLBF, 0 );
    server_argv0 = argv[0];
    parse_options( argc, argv, "d::fhk::p::vw", long_options, option_callback );

    /* setup temporary handlers before the real signal initialization is done */
    signal( SIGPIPE, SIG_IGN );
    signal( SIGHUP, sigterm_handler );
    signal( SIGINT, sigterm_handler );
    signal( SIGQUIT, sigterm_handler );
    signal( SIGTERM, sigterm_handler );
    signal( SIGABRT, sigterm_handler );
    init_limits();

    sock_init();
    open_master_socket();

    if (debug_level) fprintf( stderr, "wineserver: starting (pid=%ld)\n", (long) getpid() );
    set_current_time();
    init_signals();
    init_memory();
    init_directories( load_intl_file() );
    init_threading();
    init_registry();
    main_loop();
    return 0;
}
