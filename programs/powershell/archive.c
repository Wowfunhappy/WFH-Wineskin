/*
 * Copyright 2017 Jactry Zeng for CodeWeavers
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

#include "powershell.h"

/* zip archives: Expand-Archive and Compress-Archive as the Microsoft.PowerShell.Archive module 1.0.1.0 of Windows
 * PowerShell 5.1 does them, and the ZipFile, ZipFileExtensions and ZipArchive types of .NET 4.x. Entries are stored or
 * deflated; data streams through fixed buffers, so entries of any size work. */

static const WCHAR invalid_data[] = L"System.IO.InvalidDataException";

static DWORD crc_table[256];

static DWORD crc32( DWORD crc, const BYTE *p, size_t len )
{
    if (!crc_table[1])
    {
        unsigned int i, j;
        for (i = 0; i < 256; i++)
        {
            DWORD c = i;
            for (j = 0; j < 8; j++) c = c & 1 ? 0xedb88320 ^ (c >> 1) : c >> 1;
            crc_table[i] = c;
        }
    }
    crc = ~crc;
    while (len--) crc = crc_table[(crc ^ *p++) & 0xff] ^ (crc >> 8);
    return ~crc;
}

#define BUFFER_SIZE 65536
#define WINDOW_SIZE 65536       /* the 32768 bytes that matches refer to and the half that is being filled */

/* reads an entry's data from the archive */
struct reader
{
    HANDLE file;
    BYTE *buf;
    DWORD pos, len;
    ULONGLONG left;             /* bytes not yet read into the buffer */
};

static int read_byte( struct reader *r )
{
    if (r->pos == r->len)
    {
        DWORD want = r->left < BUFFER_SIZE ? r->left : BUFFER_SIZE, got;
        if (!want || !ReadFile( r->file, r->buf, want, &got, NULL ) || !got) { r->left = 0; return -1; }
        r->left -= got;
        r->pos = 0;
        r->len = got;
    }
    return r->buf[r->pos++];
}

/* writes what is extracted, through the window that matches copy from */
struct writer
{
    HANDLE file;
    BYTE *window;
    ULONGLONG total, flushed;
    DWORD crc;
    BOOL error;
};

static void flush_window( struct writer *w )
{
    DWORD start = w->flushed & (WINDOW_SIZE - 1), count = w->total - w->flushed, written;
    if (!count) return;
    w->crc = crc32( w->crc, w->window + start, count );
    if (!WriteFile( w->file, w->window + start, count, &written, NULL ) || written != count) w->error = TRUE;
    w->flushed = w->total;
}

static inline void put_byte( struct writer *w, BYTE b )
{
    w->window[w->total++ & (WINDOW_SIZE - 1)] = b;
    if (w->total - w->flushed == WINDOW_SIZE / 2) flush_window( w );
}

/* inflate (RFC 1951) */

#define FAST_BITS 10

struct huffman
{
    short count[16];                    /* the number of codes of each length */
    short symbol[288];                  /* symbols in the order of their codes */
    unsigned short fast[1 << FAST_BITS];        /* symbol << 4 | length of the codes up to FAST_BITS; 0: longer */
};

struct inflater
{
    struct reader *in;
    struct writer *out;
    unsigned int bits, count;
    unsigned int overrun;               /* zero bytes added behind the end of the data */
};

static const unsigned short length_base[29] =
    { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227,
      258 };
static const BYTE length_extra[29] =
    { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
static const unsigned short dist_base[30] =
    { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145,
      8193, 12289, 16385, 24577 };
static const BYTE dist_extra[30] =
    { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };

static BOOL need_bits( struct inflater *z, unsigned int n )
{
    while (z->count < n)
    {
        int b = read_byte( z->in );
        if (b < 0)
        {
            if (++z->overrun > 4) return FALSE;
            b = 0;
        }
        z->bits |= (unsigned int)b << z->count;
        z->count += 8;
    }
    return TRUE;
}

/* n bits, the first one lowest; -1 past the end */
static int get_bits( struct inflater *z, unsigned int n )
{
    int ret;
    if (!need_bits( z, n )) return -1;
    ret = z->bits & ((1u << n) - 1);
    z->bits >>= n;
    z->count -= n;
    return ret;
}

static unsigned int reverse_bits( unsigned int code, unsigned int len )
{
    unsigned int ret = 0;
    while (len--) { ret = ret << 1 | (code & 1); code >>= 1; }
    return ret;
}

/* the canonical code of the lengths; FALSE if they describe more codes than there can be */
static BOOL build_huffman( struct huffman *h, const BYTE *lengths, unsigned int n )
{
    short offs[16];
    unsigned int len, sym, code = 0, index = 0, k, j;
    int left = 1;

    memset( h->count, 0, sizeof(h->count) );
    memset( h->fast, 0, sizeof(h->fast) );
    for (sym = 0; sym < n; sym++) h->count[lengths[sym]]++;
    if (h->count[0] == n) return TRUE;
    for (len = 1; len < 16; len++)
    {
        left <<= 1;
        left -= h->count[len];
        if (left < 0) return FALSE;
    }
    offs[1] = 0;
    for (len = 1; len < 15; len++) offs[len + 1] = offs[len] + h->count[len];
    for (sym = 0; sym < n; sym++) if (lengths[sym]) h->symbol[offs[lengths[sym]]++] = sym;
    for (len = 1; len <= FAST_BITS; len++)
    {
        for (k = 0; k < h->count[len]; k++, code++)
            for (j = reverse_bits( code, len ); j < (1 << FAST_BITS); j += 1 << len)
                h->fast[j] = h->symbol[index + k] << 4 | len;
        index += h->count[len];
        code <<= 1;
    }
    return TRUE;
}

static int decode( struct inflater *z, const struct huffman *h )
{
    int code = 0, first = 0, index = 0, len, bit;
    unsigned int entry;

    if (!need_bits( z, FAST_BITS )) return -1;
    if ((entry = h->fast[z->bits & ((1 << FAST_BITS) - 1)]))
    {
        z->bits >>= entry & 15;
        z->count -= entry & 15;
        return entry >> 4;
    }
    for (len = 1; len < 16; len++)
    {
        if ((bit = get_bits( z, 1 )) < 0) return -1;
        code |= bit;
        if (code - h->count[len] < first) return h->symbol[index + (code - first)];
        index += h->count[len];
        first = (first + h->count[len]) << 1;
        code <<= 1;
    }
    return -1;
}

static BOOL inflate_codes( struct inflater *z, const struct huffman *lit, const struct huffman *dist )
{
    struct writer *w = z->out;

    for (;;)
    {
        int sym = decode( z, lit ), len, d, extra;
        if (sym < 0) return FALSE;
        if (sym < 256) { put_byte( w, sym ); continue; }
        if (sym == 256) return !w->error;
        if ((sym -= 257) >= 29 || (extra = get_bits( z, length_extra[sym] )) < 0) return FALSE;
        len = length_base[sym] + extra;
        if ((sym = decode( z, dist )) < 0 || sym >= 30 || (extra = get_bits( z, dist_extra[sym] )) < 0) return FALSE;
        d = dist_base[sym] + extra;
        if (d > w->total) return FALSE;
        while (len--) put_byte( w, w->window[(w->total - d) & (WINDOW_SIZE - 1)] );
        if (w->error) return FALSE;
    }
}

static BOOL inflate_dynamic( struct inflater *z, struct huffman *codes )
{
    static const BYTE order[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
    BYTE lengths[320];
    int nlen, ndist, ncode, i, sym, rep, len;

    if ((nlen = get_bits( z, 5 )) < 0 || (ndist = get_bits( z, 5 )) < 0 || (ncode = get_bits( z, 4 )) < 0) return FALSE;
    nlen += 257;
    ndist += 1;
    ncode += 4;
    if (nlen > 286 || ndist > 30) return FALSE;
    memset( lengths, 0, sizeof(lengths) );
    for (i = 0; i < ncode; i++)
    {
        if ((len = get_bits( z, 3 )) < 0) return FALSE;
        lengths[order[i]] = len;
    }
    if (!build_huffman( &codes[0], lengths, 19 )) return FALSE;
    for (i = 0; i < nlen + ndist; )
    {
        if ((sym = decode( z, &codes[0] )) < 0) return FALSE;
        if (sym < 16) { lengths[i++] = sym; continue; }
        len = 0;
        if (sym == 16)
        {
            if (!i || (rep = get_bits( z, 2 )) < 0) return FALSE;
            len = lengths[i - 1];
            rep += 3;
        }
        else if (sym == 17) { if ((rep = get_bits( z, 3 )) < 0) return FALSE; rep += 3; }
        else { if ((rep = get_bits( z, 7 )) < 0) return FALSE; rep += 11; }
        if (i + rep > nlen + ndist) return FALSE;
        while (rep--) lengths[i++] = len;
    }
    if (!lengths[256]) return FALSE;
    if (!build_huffman( &codes[0], lengths, nlen ) || !build_huffman( &codes[1], lengths + nlen, ndist )) return FALSE;
    return inflate_codes( z, &codes[0], &codes[1] );
}

static BOOL inflate( struct reader *in, struct writer *out )
{
    static struct huffman fixed[2];
    struct inflater z = { in, out };
    struct huffman *codes = malloc( 2 * sizeof(*codes) );
    BOOL ok = TRUE;
    int last, type;

    if (!fixed[0].count[7])
    {
        BYTE lengths[288];
        int i;
        for (i = 0; i < 288; i++) lengths[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
        build_huffman( &fixed[0], lengths, 288 );
        for (i = 0; i < 30; i++) lengths[i] = 5;
        build_huffman( &fixed[1], lengths, 30 );
    }
    do
    {
        if ((last = get_bits( &z, 1 )) < 0 || (type = get_bits( &z, 2 )) < 0) { ok = FALSE; break; }
        if (type == 0)
        {
            int len, nlen;
            z.bits >>= z.count & 7;
            z.count -= z.count & 7;
            if ((len = get_bits( &z, 16 )) < 0 || (nlen = get_bits( &z, 16 )) < 0 || len != (~nlen & 0xffff))
                ok = FALSE;
            while (ok && len--)
            {
                int b = get_bits( &z, 8 );
                if (b < 0) ok = FALSE;
                else put_byte( out, b );
            }
        }
        else if (type == 1) ok = inflate_codes( &z, &fixed[0], &fixed[1] );
        else if (type == 2) ok = inflate_dynamic( &z, codes );
        else ok = FALSE;
    } while (ok && !last);
    free( codes );
    return ok && !out->error && z.overrun * 8 <= z.count;
}

/* deflate: matches from hash chains over a window of 32768 bytes, written with the fixed codes, or as stored blocks
 * where those are smaller */

#define WSIZE 32768
#define HASH_SIZE 32768
#define MIN_MATCH 3
#define MAX_MATCH 258
#define MIN_LOOKAHEAD (MAX_MATCH + MIN_MATCH + 1)
#define MAX_DIST (WSIZE - MIN_LOOKAHEAD)
#define SYMBOLS 16384

struct deflater
{
    HANDLE in;
    BYTE *window;                       /* 2 * WSIZE */
    int *head, *prev;                   /* positions + 1 of the strings of a hash and before them; 0: none */
    unsigned int start, lookahead, block_start, chain;
    BOOL eof, store;
    unsigned short *dist, *lc;          /* the block's symbols: distance (0: literal) and length or literal */
    unsigned int symbols;
    DWORD crc;
    ULONGLONG size;                     /* of the input */
    /* output */
    HANDLE out;
    BYTE *obuf;
    DWORD opos;
    ULONGLONG written;
    unsigned int bits, count;
    BOOL error;
};

static void out_byte( struct deflater *d, BYTE b )
{
    DWORD written;
    d->obuf[d->opos++] = b;
    d->written++;
    if (d->opos < BUFFER_SIZE) return;
    if (!WriteFile( d->out, d->obuf, d->opos, &written, NULL ) || written != d->opos) d->error = TRUE;
    d->opos = 0;
}

static void put_bits( struct deflater *d, unsigned int value, unsigned int n )
{
    d->bits |= value << d->count;
    d->count += n;
    while (d->count >= 8)
    {
        out_byte( d, d->bits );
        d->bits >>= 8;
        d->count -= 8;
    }
}

static void align_bits( struct deflater *d )
{
    if (d->count) out_byte( d, d->bits );
    d->bits = d->count = 0;
}

/* a symbol of the fixed literal/length code */
static void put_literal( struct deflater *d, unsigned int sym )
{
    if (sym < 144) put_bits( d, reverse_bits( 0x30 + sym, 8 ), 8 );
    else if (sym < 256) put_bits( d, reverse_bits( 0x190 + sym - 144, 9 ), 9 );
    else if (sym < 280) put_bits( d, reverse_bits( sym - 256, 7 ), 7 );
    else put_bits( d, reverse_bits( 0xc0 + sym - 280, 8 ), 8 );
}

static unsigned int length_code( unsigned int len )
{
    unsigned int i = 28;
    while (length_base[i] > len) i--;
    return i;
}

static unsigned int dist_code( unsigned int dist )
{
    unsigned int i = 29;
    while (dist_base[i] > dist) i--;
    return i;
}

static void flush_block( struct deflater *d, BOOL last )
{
    unsigned int len = d->start - d->block_start, i;
    ULONGLONG fixed_bits = 3 + 7, stored_bits;

    for (i = 0; i < d->symbols; i++)
    {
        if (!d->dist[i]) fixed_bits += d->lc[i] < 144 ? 8 : 9;
        else
        {
            unsigned int lcode = length_code( d->lc[i] ), dcode = dist_code( d->dist[i] );
            fixed_bits += (lcode + 257 < 280 ? 7 : 8) + length_extra[lcode] + 5 + dist_extra[dcode];
        }
    }
    stored_bits = 3 + 7 + 32 + 8 * (ULONGLONG)len;
    if (d->store || stored_bits < fixed_bits)
    {
        put_bits( d, last, 1 );
        put_bits( d, 0, 2 );
        align_bits( d );
        put_bits( d, len, 16 );
        put_bits( d, ~len & 0xffff, 16 );
        for (i = 0; i < len; i++) out_byte( d, d->window[d->block_start + i] );
    }
    else
    {
        put_bits( d, last, 1 );
        put_bits( d, 1, 2 );
        for (i = 0; i < d->symbols; i++)
        {
            if (!d->dist[i]) { put_literal( d, d->lc[i] ); continue; }
            {
                unsigned int lcode = length_code( d->lc[i] ), dcode = dist_code( d->dist[i] );
                put_literal( d, lcode + 257 );
                put_bits( d, d->lc[i] - length_base[lcode], length_extra[lcode] );
                put_bits( d, reverse_bits( dcode, 5 ), 5 );
                put_bits( d, d->dist[i] - dist_base[dcode], dist_extra[dcode] );
            }
        }
        put_literal( d, 256 );
    }
    if (last) align_bits( d );
    d->symbols = 0;
    d->block_start = d->start;
}

static void fill_window( struct deflater *d )
{
    DWORD got;

    if (d->start >= 2 * WSIZE - MIN_LOOKAHEAD)
    {
        unsigned int i;
        flush_block( d, FALSE );
        memmove( d->window, d->window + WSIZE, WSIZE );
        d->start -= WSIZE;
        d->block_start -= WSIZE;
        for (i = 0; i < HASH_SIZE; i++) d->head[i] = d->head[i] > WSIZE ? d->head[i] - WSIZE : 0;
        for (i = 0; i < WSIZE; i++) d->prev[i] = d->prev[i] > WSIZE ? d->prev[i] - WSIZE : 0;
    }
    while (!d->eof && d->start + d->lookahead < 2 * WSIZE)
    {
        DWORD room = 2 * WSIZE - d->start - d->lookahead;
        if (!ReadFile( d->in, d->window + d->start + d->lookahead, room, &got, NULL ) || !got) { d->eof = TRUE; break; }
        d->crc = crc32( d->crc, d->window + d->start + d->lookahead, got );
        d->size += got;
        d->lookahead += got;
        if (d->lookahead >= MIN_LOOKAHEAD) break;
    }
}

static unsigned int hash_at( const BYTE *p ) { return ((p[0] << 10) ^ (p[1] << 5) ^ p[2]) & (HASH_SIZE - 1); }

static void insert_string( struct deflater *d, unsigned int pos )
{
    unsigned int h = hash_at( d->window + pos );
    d->prev[pos & (WSIZE - 1)] = d->head[h];
    d->head[h] = pos + 1;
}

static unsigned int longest_match( struct deflater *d, unsigned int *dist )
{
    unsigned int pos = d->start, limit = pos > MAX_DIST ? pos - MAX_DIST : 0, best = 0, chain = d->chain;
    unsigned int max_len = min( MAX_MATCH, d->lookahead );
    int cur = d->head[hash_at( d->window + pos )] - 1;
    const BYTE *here = d->window + pos;

    while (cur >= (int)limit && cur < (int)pos && chain--)
    {
        const BYTE *there = d->window + cur;
        unsigned int len = 0;
        if (there[best] == here[best])
        {
            while (len < max_len && there[len] == here[len]) len++;
            if (len > best)
            {
                best = len;
                *dist = pos - cur;
                if (len == max_len) break;
            }
        }
        cur = d->prev[cur & (WSIZE - 1)] - 1;
    }
    return best >= MIN_MATCH ? best : 0;
}

static void add_symbol( struct deflater *d, unsigned int dist, unsigned int lc )
{
    d->dist[d->symbols] = dist;
    d->lc[d->symbols++] = lc;
}

/* compresses a file to the archive; level: 0 optimal, 1 fastest, 2 no compression */
static BOOL deflate_file( HANDLE in, HANDLE out, int level, DWORD *crc, ULONGLONG *size, ULONGLONG *csize )
{
    struct deflater d = { in };
    DWORD written;

    d.out = out;
    d.window = malloc( 2 * WSIZE + MAX_MATCH );
    d.head = calloc( HASH_SIZE, sizeof(int) );
    d.prev = calloc( WSIZE, sizeof(int) );
    d.dist = malloc( SYMBOLS * sizeof(*d.dist) );
    d.lc = malloc( SYMBOLS * sizeof(*d.lc) );
    d.obuf = malloc( BUFFER_SIZE );
    d.store = level == 2;
    d.chain = level == 1 ? 8 : 128;
    for (;;)
    {
        unsigned int len, dist = 0;

        if (d.lookahead < MIN_LOOKAHEAD) fill_window( &d );
        if (!d.lookahead) break;
        if (d.symbols >= SYMBOLS - 1 || d.start - d.block_start >= 65535 - MAX_MATCH) flush_block( &d, FALSE );
        len = !d.store && d.lookahead >= MIN_MATCH ? longest_match( &d, &dist ) : 0;
        if (!len)
        {
            if (d.lookahead >= MIN_MATCH) insert_string( &d, d.start );
            add_symbol( &d, 0, d.window[d.start] );
            d.start++;
            d.lookahead--;
            continue;
        }
        add_symbol( &d, dist, len );
        d.lookahead -= len;
        while (len--)
        {
            if (d.lookahead + len + 1 >= MIN_MATCH) insert_string( &d, d.start );
            d.start++;
        }
    }
    flush_block( &d, TRUE );
    if (d.opos && (!WriteFile( out, d.obuf, d.opos, &written, NULL ) || written != d.opos)) d.error = TRUE;
    *crc = d.crc;
    *size = d.size;
    *csize = d.written;
    free( d.window );
    free( d.head );
    free( d.prev );
    free( d.dist );
    free( d.lc );
    free( d.obuf );
    return !d.error;
}

/* the archive's directory */

struct zip_entry
{
    WCHAR *name;
    ULONGLONG offset, size, csize;
    DWORD crc, dos_time, attributes;
    WORD method, flags, made_by, needed;
    BOOL deleted;
};

struct zip
{
    WCHAR *path;
    HANDLE file;
    struct zip_entry *entries;
    unsigned int count;
    int mode;                           /* ZipArchiveMode: 0 read, 1 create, 2 update */
    struct value *added;                /* new entries waiting for Dispose(): hash tables of Name, Source, Level */
    BOOL disposed;
};

static WORD get16( const BYTE *p ) { return p[0] | p[1] << 8; }
static DWORD get32( const BYTE *p ) { return p[0] | p[1] << 8 | p[2] << 16 | (DWORD)p[3] << 24; }
static ULONGLONG get64( const BYTE *p ) { return get32( p ) | (ULONGLONG)get32( p + 4 ) << 32; }

static BOOL read_at( HANDLE file, ULONGLONG offset, void *buf, DWORD size )
{
    LARGE_INTEGER pos;
    DWORD got;
    pos.QuadPart = offset;
    return SetFilePointerEx( file, pos, NULL, FILE_BEGIN ) && ReadFile( file, buf, size, &got, NULL ) && got == size;
}

static WCHAR *entry_name( const BYTE *p, DWORD len, WORD flags )
{
    return string_value( bytes_to_text( (const char *)p, len, flags & 0x800 ? CP_UTF8 : CP_ACP ) )->s;
}

/* reads the central directory; NULL or the message of the error */
static const WCHAR *read_directory( struct zip *zip )
{
    LARGE_INTEGER length;
    ULONGLONG start, cd_offset, cd_size, count;
    DWORD tail_size, i;
    BYTE *tail, *p, *end, *cd;
    int at;

    if (!GetFileSizeEx( zip->file, &length )) return L"End of Central Directory record could not be found.";
    tail_size = min( length.QuadPart, 65557 );
    start = length.QuadPart - tail_size;
    tail = xalloc_data( tail_size + 1 );
    if (tail_size < 22 || !read_at( zip->file, start, tail, tail_size ))
        return L"End of Central Directory record could not be found.";
    for (at = tail_size - 22; at >= 0; at--) if (get32( tail + at ) == 0x06054b50) break;
    if (at < 0) return L"End of Central Directory record could not be found.";
    count = get16( tail + at + 10 );
    cd_size = get32( tail + at + 12 );
    cd_offset = get32( tail + at + 16 );
    if (at >= 20 && get32( tail + at - 20 ) == 0x07064b50)  /* Zip64 */
    {
        BYTE rec[56];
        if (!read_at( zip->file, get64( tail + at - 12 ), rec, sizeof(rec) ) || get32( rec ) != 0x06064b50)
            return L"Zip 64 End of Central Directory Record not where indicated.";
        count = get64( rec + 32 );
        cd_size = get64( rec + 40 );
        cd_offset = get64( rec + 48 );
    }
    if (cd_offset + cd_size > (ULONGLONG)length.QuadPart || cd_size > 0x7fffffff || count > cd_size / 46 + 1)
        return L"Central Directory corrupt.";
    cd = xalloc_data( cd_size + 1 );
    if (cd_size && !read_at( zip->file, cd_offset, cd, cd_size )) return L"Central Directory corrupt.";
    zip->entries = xalloc( (count + 1) * sizeof(*zip->entries) );
    for (p = cd, end = cd + cd_size, i = 0; p + 46 <= end && get32( p ) == 0x02014b50; i++)
    {
        struct zip_entry *e = &zip->entries[i];
        DWORD name_len = get16( p + 28 ), extra_len = get16( p + 30 ), comment_len = get16( p + 32 );
        const BYTE *extra = p + 46 + name_len, *x;

        if (i >= count || p + 46 + name_len + extra_len + comment_len > end) return L"Central Directory corrupt.";
        e->made_by = get16( p + 4 );
        e->needed = get16( p + 6 );
        e->flags = get16( p + 8 );
        e->method = get16( p + 10 );
        e->dos_time = get32( p + 12 );
        e->crc = get32( p + 16 );
        e->csize = get32( p + 20 );
        e->size = get32( p + 24 );
        e->attributes = get32( p + 38 );
        e->offset = get32( p + 42 );
        e->name = entry_name( p + 46, name_len, e->flags );
        for (x = extra; x + 4 <= extra + extra_len; x += 4 + get16( x + 2 ))
        {
            const BYTE *v = x + 4, *v_end = v + get16( x + 2 );
            if (get16( x ) != 1) continue;
            if (e->size == 0xffffffff && v + 8 <= v_end) { e->size = get64( v ); v += 8; }
            if (e->csize == 0xffffffff && v + 8 <= v_end) { e->csize = get64( v ); v += 8; }
            if (e->offset == 0xffffffff && v + 8 <= v_end) e->offset = get64( v );
        }
        p += 46 + name_len + extra_len + comment_len;
    }
    if (i != count)
        return L"Number of entries expected in End Of Central Directory does not correspond to number of entries in "
               L"Central Directory.";
    zip->count = i;
    return NULL;
}

static struct zip *open_zip( const WCHAR *path, const WCHAR **error )
{
    struct zip *zip = xalloc( sizeof(*zip) );

    zip->path = xstrdup( path );
    zip->file = CreateFileW( path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL );
    if (zip->file == INVALID_HANDLE_VALUE)
    {
        WCHAR *message;
        file_exception( GetLastError(), path, &message );
        *error = message;
        return NULL;
    }
    if ((*error = read_directory( zip )))
    {
        CloseHandle( zip->file );
        return NULL;
    }
    return zip;
}

static void close_zip( struct zip *zip )
{
    if (zip->file && zip->file != INVALID_HANDLE_VALUE) CloseHandle( zip->file );
    zip->file = NULL;
}

/* where an entry's data starts */
static BOOL data_offset( struct zip *zip, const struct zip_entry *e, ULONGLONG *offset )
{
    BYTE header[30];
    if (!read_at( zip->file, e->offset, header, sizeof(header) ) || get32( header ) != 0x04034b50) return FALSE;
    *offset = e->offset + 30 + get16( header + 26 ) + get16( header + 28 );
    return TRUE;
}

static void dos_to_filetime( DWORD dos_time, FILETIME *ft )
{
    FILETIME local;
    if (!DosDateTimeToFileTime( HIWORD(dos_time), LOWORD(dos_time), &local )) DosDateTimeToFileTime( 0x21, 0, &local );
    LocalFileTimeToFileTime( &local, ft );
}

static DWORD filetime_to_dos( const FILETIME *ft )
{
    FILETIME local;
    WORD date = 0x21, time = 0;
    FileTimeToLocalFileTime( ft, &local );
    if (!FileTimeToDosDateTime( &local, &date, &time )) { date = 0x21; time = 0; }
    return (DWORD)date << 16 | time;
}

static BOOL is_separator( WCHAR c ) { return c == '/' || c == '\\'; }

/* extracts an entry to a file; NULL or the message of the error */
static const WCHAR *extract_entry( struct zip *zip, const struct zip_entry *e, const WCHAR *path, BOOL overwrite )
{
    struct reader r = { zip->file };
    struct writer w = { NULL };
    ULONGLONG offset;
    LARGE_INTEGER pos;
    FILETIME ft;
    BOOL ok;

    if ((e->method != 0 && e->method != 8) || e->flags & 1)
        return L"The archive entry was compressed using an unsupported compression method.";
    if (!data_offset( zip, e, &offset )) return L"A local file header is corrupt.";
    w.file = CreateFileW( path, GENERIC_WRITE, 0, NULL, overwrite ? CREATE_ALWAYS : CREATE_NEW, 0, NULL );
    if (w.file == INVALID_HANDLE_VALUE)
    {
        WCHAR *message;
        if (GetLastError() == ERROR_FILE_EXISTS || GetLastError() == ERROR_ALREADY_EXISTS)
            return format( L"The file '%s' already exists.", path );
        file_exception( GetLastError(), path, &message );
        return message;
    }
    pos.QuadPart = offset;
    SetFilePointerEx( zip->file, pos, NULL, FILE_BEGIN );
    r.buf = malloc( BUFFER_SIZE );
    r.left = e->csize;
    w.window = malloc( WINDOW_SIZE );
    if (e->method == 8) ok = inflate( &r, &w );
    else
    {
        int b;
        while ((b = read_byte( &r )) >= 0) put_byte( &w, b );
        ok = w.total == e->csize;
    }
    flush_window( &w );
    free( r.buf );
    free( w.window );
    ok = ok && !w.error && w.total == e->size && w.crc == e->crc;
    dos_to_filetime( e->dos_time, &ft );
    SetFileTime( w.file, NULL, NULL, &ft );
    CloseHandle( w.file );
    if (!ok)
    {
        DeleteFileW( path );
        return w.error ? system_message( GetLastError() ) : L"Found invalid data while decoding.";
    }
    return NULL;
}

/* writing archives */

struct bytes
{
    BYTE *data;
    size_t len, size;
};

static void add_bytes( struct bytes *b, const void *data, size_t len )
{
    if (b->len + len > b->size)
    {
        size_t size = max( b->size * 2, b->len + len + 256 );
        BYTE *bigger = xalloc_data( size );
        if (b->len) memcpy( bigger, b->data, b->len );
        b->data = bigger;
        b->size = size;
    }
    memcpy( b->data + b->len, data, len );
    b->len += len;
}

static void add16( struct bytes *b, WORD v ) { BYTE x[2] = { v, v >> 8 }; add_bytes( b, x, 2 ); }
static void add32( struct bytes *b, DWORD v ) { add16( b, v ); add16( b, v >> 16 ); }

static void put32( BYTE *p, DWORD v ) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }

struct zip_writer
{
    HANDLE file;
    ULONGLONG offset;
    struct bytes directory;
    unsigned int count;
    BOOL error;
};

static void write_bytes( struct zip_writer *z, const void *data, DWORD len )
{
    DWORD written;
    if (!WriteFile( z->file, data, len, &written, NULL ) || written != len) z->error = TRUE;
    z->offset += len;
}

/* the name's bytes: UTF-8 with flag 0x800 if it is not all ASCII */
static struct value *name_bytes( const WCHAR *name, WORD *flags )
{
    const WCHAR *p;
    for (p = name; *p && *p < 0x80; p++) ;
    *flags = *p ? 0x800 : 0;
    return encode_text( name, wcslen( name ), *p ? CP_UTF8 : 20127 );
}

/* writes the local header of an entry and adds its directory record; the sizes and CRC are filled in later */
static void start_entry( struct zip_writer *z, const struct zip_entry *e, struct value *name, ULONGLONG *header_at )
{
    struct bytes h = { NULL };

    *header_at = z->offset;
    add32( &h, 0x04034b50 );
    add16( &h, e->needed );
    add16( &h, e->flags );
    add16( &h, e->method );
    add32( &h, e->dos_time );
    add32( &h, e->crc );
    add32( &h, e->csize );
    add32( &h, e->size );
    add16( &h, name->count );
    add16( &h, 0 );
    add_bytes( &h, name->bytes, name->count );
    write_bytes( z, h.data, h.len );
}

static void finish_entry( struct zip_writer *z, const struct zip_entry *e, struct value *name, ULONGLONG header_at )
{
    struct bytes *d = &z->directory;
    BYTE fields[12];
    LARGE_INTEGER pos;
    DWORD written;

    put32( fields, e->crc );
    put32( fields + 4, e->csize );
    put32( fields + 8, e->size );
    pos.QuadPart = header_at + 14;
    if (!SetFilePointerEx( z->file, pos, NULL, FILE_BEGIN ) ||
        !WriteFile( z->file, fields, sizeof(fields), &written, NULL ) || written != sizeof(fields))
        z->error = TRUE;
    pos.QuadPart = z->offset;
    SetFilePointerEx( z->file, pos, NULL, FILE_BEGIN );
    if (e->size > 0xfffffffe || e->csize > 0xfffffffe || header_at > 0xfffffffe) z->error = TRUE;
    add32( d, 0x02014b50 );
    add16( d, e->made_by );
    add16( d, e->needed );
    add16( d, e->flags );
    add16( d, e->method );
    add32( d, e->dos_time );
    add32( d, e->crc );
    add32( d, e->csize );
    add32( d, e->size );
    add16( d, name->count );
    add16( d, 0 );
    add16( d, 0 );
    add16( d, 0 );
    add16( d, 0 );
    add32( d, e->attributes );
    add32( d, header_at );
    add_bytes( d, name->bytes, name->count );
    z->count++;
}

/* copies an entry of another archive as it is */
static void copy_entry( struct zip_writer *z, struct zip *from, const struct zip_entry *e )
{
    struct zip_entry copy = *e;
    struct value *name = name_bytes( e->name, &copy.flags );
    ULONGLONG offset, header_at, left = e->csize;
    BYTE *buf;

    copy.flags = (e->flags & ~0x808) | copy.flags;
    if (!data_offset( from, e, &offset )) { z->error = TRUE; return; }
    start_entry( z, &copy, name, &header_at );
    buf = malloc( BUFFER_SIZE );
    while (left && !z->error)
    {
        DWORD chunk = left < BUFFER_SIZE ? left : BUFFER_SIZE;
        if (!read_at( from->file, offset, buf, chunk )) { z->error = TRUE; break; }
        write_bytes( z, buf, chunk );
        offset += chunk;
        left -= chunk;
    }
    free( buf );
    finish_entry( z, &copy, name, header_at );
}

/* adds a file, or a directory or empty entry when source is NULL; level as in deflate_file. NULL or an error message */
static const WCHAR *add_entry( struct zip_writer *z, const WCHAR *name, const WCHAR *source, int level,
                               const FILETIME *time )
{
    struct zip_entry e = { NULL };
    struct value *bytes = name_bytes( name, &e.flags );
    ULONGLONG header_at;
    FILETIME now;

    e.made_by = 20;
    e.needed = 20;
    if (time) e.dos_time = filetime_to_dos( time );
    else
    {
        GetSystemTimeAsFileTime( &now );
        e.dos_time = filetime_to_dos( &now );
    }
    if (source)
    {
        HANDLE in = CreateFileW( source, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0,
                                 NULL );
        WCHAR *message;
        if (in == INVALID_HANDLE_VALUE)
        {
            file_exception( GetLastError(), source, &message );
            return message;
        }
        e.method = 8;
        start_entry( z, &e, bytes, &header_at );
        if (!deflate_file( in, z->file, level, &e.crc, &e.size, &e.csize )) z->error = TRUE;
        CloseHandle( in );
        z->offset += e.csize;
    }
    else
    {
        e.needed = 10;
        start_entry( z, &e, bytes, &header_at );
    }
    finish_entry( z, &e, bytes, header_at );
    return NULL;
}

static void end_zip( struct zip_writer *z )
{
    struct bytes end = { NULL };
    ULONGLONG cd_offset = z->offset;

    write_bytes( z, z->directory.data, z->directory.len );
    add32( &end, 0x06054b50 );
    add16( &end, 0 );
    add16( &end, 0 );
    add16( &end, z->count );
    add16( &end, z->count );
    add32( &end, z->directory.len );
    add32( &end, cd_offset );
    add16( &end, 0 );
    write_bytes( z, end.data, end.len );
    if (z->count > 0xffff || cd_offset > 0xfffffffe) z->error = TRUE;
}

/* the list of what Compress-Archive, CreateFromDirectory and Dispose() write: hash tables of Name, Source (NULL: a
 * directory), Level and Time */
static void add_item( struct value *list, const WCHAR *name, const WCHAR *source, int level )
{
    struct value *h = new_hash( FALSE );
    hash_set( h, new_string( L"Name" ), new_string( name ) );
    hash_set( h, new_string( L"Source" ), new_string( source ) );
    hash_set( h, new_string( L"Level" ), new_int( level ) );
    array_add( list, h );
}

/* writes an archive of the entries of old that are not deleted (nor replaced by an item of the same name), then the
 * items; NULL or an error message */
static const WCHAR *write_zip( const WCHAR *path, struct zip *old, struct value *items, BOOL replace )
{
    struct zip_writer z = { NULL };
    WCHAR *target = old ? format( L"%s.tmp%lu", path, GetCurrentProcessId() ) : xstrdup( path ), *message;
    unsigned int i, j;

    z.file = CreateFileW( target, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL );
    if (z.file == INVALID_HANDLE_VALUE)
    {
        file_exception( GetLastError(), path, &message );
        return message;
    }
    for (i = 0; old && i < old->count; i++)
    {
        if (old->entries[i].deleted) continue;
        for (j = 0; replace && j < items->count; j++)
            if (same( to_string( hash_get( item( items, j ), L"Name" ) ), old->entries[i].name )) break;
        if (!replace || j == items->count) copy_entry( &z, old, &old->entries[i] );
    }
    for (i = 0; i < items->count && !z.error; i++)
    {
        struct value *h = item( items, i ), *source = hash_get( h, L"Source" );
        const WCHAR *error;
        FILETIME ft, *time = NULL;
        WIN32_FILE_ATTRIBUTE_DATA attr;

        if (source->type != V_NULL && GetFileAttributesExW( source->s, GetFileExInfoStandard, &attr ))
        {
            ft = attr.ftLastWriteTime;
            time = &ft;
        }
        if ((error = add_entry( &z, to_string( hash_get( h, L"Name" ) ), source->type == V_NULL ? NULL : source->s,
                                to_int( hash_get( h, L"Level" ) ), time )))
        {
            CloseHandle( z.file );
            DeleteFileW( target );
            return error;
        }
    }
    end_zip( &z );
    CloseHandle( z.file );
    if (z.error)
    {
        DeleteFileW( target );
        return L"The archive is too large or could not be written.";
    }
    if (old)
    {
        close_zip( old );
        if (!MoveFileExW( target, path, MOVEFILE_REPLACE_EXISTING ))
        {
            DeleteFileW( target );
            file_exception( GetLastError(), path, &message );
            return message;
        }
    }
    return NULL;
}

/* directories */

static BOOL create_directories( const WCHAR *path )
{
    WCHAR *parent;
    DWORD attr = GetFileAttributesW( path );
    if (attr != INVALID_FILE_ATTRIBUTES) return (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
    parent = path_parent( path );
    if (*parent && wcscmp( parent, path ) && !create_directories( parent )) return FALSE;
    return CreateDirectoryW( path, NULL ) || GetLastError() == ERROR_ALREADY_EXISTS;
}

/* the full path an entry extracts to below a directory, NULL if it would be outside it; *directory: the entry is one */
static WCHAR *entry_path( const WCHAR *dest, const WCHAR *name, BOOL *directory )
{
    WCHAR *joined = join_path( dest, name ), *full, *p, *base = full_path( dest );
    size_t len = wcslen( base );

    for (p = joined; *p; p++) if (*p == '/') *p = '\\';
    *directory = *name && is_separator( name[wcslen( name ) - 1] );
    full = full_path( joined );
    if (len && base[len - 1] == '\\') base[--len] = 0;
    if (wcsnicmp( full, base, len ) || (full[len] != '\\' && full[len])) return NULL;
    if (!full[len] || !full[len + 1]) *directory = TRUE;
    return full;
}

/* Expand-Archive */

/* the one existing file system path a text names; terminating errors as the module gives them */
static WCHAR *resolve_one( const WCHAR *param, const WCHAR *given, BOOL literal )
{
    struct value *paths = resolve_paths( given, literal );

    if (paths->count > 1)
        raise_statement_error( new_error( new_exception( L"System.IO.IOException", format(
            L"The archive file path '%s' specified as input to the %s parameter is resolving to multiple file system "
            L"paths. Provide a unique path to the %s parameter where the archive file has to be created.", given,
            param, param ), NULL ), L"InvalidArgument", L"InvalidArchiveFilePath", new_string( given ) ) );
    if (!paths->count || wcschr( item( paths, 0 )->s, ':' ) != item( paths, 0 )->s + 1 ||
        GetFileAttributesW( item( paths, 0 )->s ) == INVALID_FILE_ATTRIBUTES)
        raise_statement_error( new_error( new_exception( L"System.InvalidOperationException", format(
            L"The path '%s' either does not exist or is not a valid file system path.", given ), NULL ),
            L"InvalidArgument", L"ArchiveCmdletPathNotFound", new_string( given ) ) );
    return item( paths, 0 )->s;
}

/* the text of a path from the pipeline: a file's full name, or the value as text */
static WCHAR *input_path( struct value *v )
{
    struct value *full = v->type == V_OBJECT ? get_member( v, L"FullName" ) : NULL;
    return to_string( full ? full : v );
}

static void DECLSPEC_NORETURN archive_error( const WCHAR *exception, const WCHAR *category, const WCHAR *id,
                                             struct value *target, const WCHAR *message )
{
    raise_statement_error( new_error( new_exception( exception, message, NULL ), category, id, target ) );
}

static void DECLSPEC_NORETURN constructor_error( const WCHAR *message )
{
    raise_statement_error( new_error( new_exception( L"System.Management.Automation.MethodInvocationException",
        format( L"Exception calling \".ctor\" with \"3\" argument(s): \"%s\"", message ),
        new_exception( invalid_data, message, NULL ) ), L"InvalidOperation", L"ConstructorInvokedThrowException",
        null ) );
}

struct expansion
{
    struct call *c;
    struct zip *zip;
    const WCHAR *source, *dest;
    BOOL force;
    struct value *created;              /* what to delete when the expansion does not finish */
};

static void expand_entries( void *arg )
{
    struct expansion *x = arg;
    unsigned int i;

    for (i = 0; i < x->zip->count; i++)
    {
        const struct zip_entry *e = &x->zip->entries[i];
        BOOL directory;
        WCHAR *path = entry_path( x->dest, e->name, &directory ), *parent;
        const WCHAR *error;
        DWORD attr;

        if (!path)
            archive_error( L"System.IO.IOException", L"InvalidArgument", L"InvalidArchiveEntryPath",
                           new_string( e->name ), L"Extracting Zip entry would have resulted in a file outside the "
                                                  L"specified destination directory." );
        if (directory)
        {
            if (GetFileAttributesW( path ) != INVALID_FILE_ATTRIBUTES) continue;
            if (create_directories( path )) array_add( x->created, new_string( path ) );
            continue;
        }
        parent = path_parent( path );
        if (GetFileAttributesW( parent ) == INVALID_FILE_ATTRIBUTES)
        {
            if (!create_directories( parent )) throw_file_error( GetLastError(), parent );
            array_add( x->created, new_string( parent ) );
        }
        if ((attr = GetFileAttributesW( path )) != INVALID_FILE_ATTRIBUTES)
        {
            if (!x->force)
            {
                write_error( L"System.IO.IOException", L"InvalidOperation", L"ExpandArchiveFileExists",
                             new_string( path ), L"Failed to create file '%s' while expanding the archive file '%s' "
                             L"contents as the file '%s' already exists. Use the -Force parameter if you want to "
                             L"overwrite the existing directory '%s' contents when expanding the archive file.", path,
                             x->source, path, path );
                continue;
            }
            if (attr & FILE_ATTRIBUTE_DIRECTORY) delete_tree( path, TRUE );
            else
            {
                if (attr & FILE_ATTRIBUTE_READONLY) SetFileAttributesW( path, attr & ~FILE_ATTRIBUTE_READONLY );
                DeleteFileW( path );
            }
        }
        if ((error = extract_entry( x->zip, e, path, FALSE )))
        {
            method_name = L"ExtractToFile";
            method_argc = 3;
            throw_method( wcsstr( error, L"already exists" ) ? L"System.IO.IOException" : invalid_data, L"%s", error );
        }
        array_add( x->created, new_string( path ) );
    }
}

static void expand_one( struct call *c, const WCHAR *given, BOOL literal, const WCHAR *dest )
{
    struct expansion x = { c };
    const WCHAR *error;
    WCHAR *source = resolve_one( literal ? L"LiteralPath" : L"Path", given, literal );
    enum flow flow;
    unsigned int i;

    if (GetFileAttributesW( source ) & FILE_ATTRIBUTE_DIRECTORY)
        archive_error( L"System.IO.IOException", L"InvalidArgument", L"PathNotFound", new_string( source ),
                       format( L"The path '%s' either does not exist or is not a valid file system path.", source ) );
    if (!same( path_extension( source ), L".zip" ))
        archive_error( L"System.IO.IOException", L"InvalidArgument", L"NotSupportedArchiveFileExtension",
                       new_string( path_extension( source ) ), format( L"%s is not a supported archive file format. "
                       L".zip is the only supported archive file format.", path_extension( source ) ) );
    x.created = new_array();
    if (!dest)  /* a directory of the archive's name in the current one */
    {
        const WCHAR *name = path_name( source );
        dest = join_path( current_directory(), xstrndup( name, wcslen( name ) - 4 ) );
        if (!is_directory( dest ) && !create_directories( dest )) throw_file_error( GetLastError(), dest );
    }
    if (!(x.zip = open_zip( source, &error ))) constructor_error( error );
    x.source = source;
    x.dest = dest;
    x.force = flag_arg( c, L"Force" );
    flow = protect( expand_entries, &x );
    close_zip( x.zip );
    if (flow == FLOW_NONE) return;
    for (i = x.created->count; i--; )  /* the archive was not expanded completely */
    {
        WCHAR *path = item( x.created, i )->s;
        if (is_directory( path )) delete_tree( path, TRUE );
        else DeleteFileW( path );
    }
    raise_flow( flow );
}

void cmd_expand_archive( struct call *c )
{
    WCHAR *path = string_arg( c, L"Path" ), *literal = string_arg( c, L"LiteralPath" ),
        *dest = string_arg( c, L"DestinationPath" );
    unsigned int i;

    if (!path && !literal && !c->input->count)
        throw_error( binding_exception, L"InvalidArgument", L"MissingMandatoryParameter", null,
                     L"Cannot process command because of one or more missing mandatory parameters: Path." );
    if (dest)  /* made before the archive is looked at */
    {
        if (!*dest)
            throw_error( binding_exception, L"InvalidData", L"ParameterArgumentValidationError", null,
                         L"Cannot validate argument on parameter 'DestinationPath'. The argument is null or empty. "
                         L"Provide an argument that is not null or empty, and then try the command again." );
        dest = item( resolve_paths( dest, TRUE ), 0 )->s;
        if (!is_directory( dest ) && !create_directories( dest ))
            throw_error( L"System.IO.IOException", L"WriteError", L"DirectoryExist", new_string( dest ),
                         L"An item with the specified name %s already exists.", dest );
    }
    if (path || literal) expand_one( c, path ? path : literal, !path, dest );
    else for (i = 0; i < c->input->count; i++)
    {
        struct value *v = item( c->input, i );
        expand_one( c, input_path( v ), v->type == V_OBJECT, dest );
    }
}

/* Compress-Archive */

static int compression_level( struct value *v )
{
    WCHAR *s = v ? to_string( v ) : xstrdup( L"Optimal" );
    if (same( s, L"Optimal" )) return 0;
    if (same( s, L"Fastest" )) return 1;
    if (same( s, L"NoCompression" )) return 2;
    throw_error( binding_exception, L"InvalidData", L"ParameterArgumentValidationError", null,
                 L"Cannot validate argument on parameter 'CompressionLevel'. The argument \"%s\" does not belong to "
                 L"the set \"Optimal,NoCompression,Fastest\" specified by the ValidateSet attribute. Supply an argument "
                 L"that is in the set and then try the command again.", s );
}

static BOOL has_files( const WCHAR *dir )
{
    WIN32_FIND_DATAW data;
    HANDLE find = FindFirstFileW( join_path( dir, L"*" ), &data );
    BOOL ret = FALSE;
    if (find == INVALID_HANDLE_VALUE) return FALSE;
    do if (!(data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) ret = TRUE;
    while (!ret && FindNextFileW( find, &data ));
    FindClose( find );
    return ret;
}

/* what Get-ChildItem -Recurse lists of a directory (no hidden items, each directory's items before those of its
 * directories), as entries named from prefix on; a directory without files is an entry of its own */
static void add_directory_items( struct value *items, const WCHAR *dir, size_t prefix, int level )
{
    struct value *all = list_directory( dir, L"*", FALSE, 3 );
    unsigned int i;

    for (i = 0; i < all->count; i++)
    {
        struct file_data *data = item( all, i )->obj->data;
        WCHAR *name;
        if (data->attr.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN || wcslen( data->path ) <= prefix) continue;
        name = trimmed( data->path + prefix, data->path + wcslen( data->path ) );
        if (!(data->attr.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) add_item( items, name, data->path, level );
        else if (!has_files( data->path )) add_item( items, format( L"%s\\", name ), NULL, level );
    }
    for (i = 0; i < all->count; i++)
    {
        struct file_data *data = item( all, i )->obj->data;
        if (data->attr.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_REPARSE_POINT)) continue;
        if (data->attr.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            add_directory_items( items, data->path, prefix, level );
    }
}

void cmd_compress_archive( struct call *c )
{
    struct value *paths = arg( c, L"Path" ), *literal = arg( c, L"LiteralPath" ), *list = new_array(),
        *resolved = new_array(), *items = new_array();
    WCHAR *dest = string_arg( c, L"DestinationPath" ), *parent, *name;
    const WCHAR *ext, *error;
    int level = compression_level( arg( c, L"CompressionLevel" ) );
    BOOL update = flag_arg( c, L"Update" ), force = flag_arg( c, L"Force" ), exists;
    struct zip *old = NULL;
    unsigned int i, j, files;

    if (update && force)
        throw_error( binding_exception, L"InvalidArgument", L"AmbiguousParameterSet", null,
                     L"Parameter set cannot be resolved using the specified named parameters." );
    if (!dest)
        throw_error( binding_exception, L"InvalidArgument", L"MissingMandatoryParameter", null,
                     L"Cannot process command because of one or more missing mandatory parameters: DestinationPath." );
    output_add( list, paths ? paths : literal ? literal : c->input );
    if (!list->count)
        throw_error( binding_exception, L"InvalidArgument", L"MissingMandatoryParameter", null,
                     L"Cannot process command because of one or more missing mandatory parameters: Path." );
    parent = path_parent( dest );
    name = xstrdup( path_name( dest ) );
    if (!*parent) parent = xstrdup( L"." );
    if (!is_directory( full_path( parent ) ))
        raise_statement_error( new_error( new_exception( L"System.InvalidOperationException", format(
            L"The path '%s' either does not exist or is not a valid file system path.", parent ), NULL ),
            L"InvalidArgument", L"ArchiveCmdletPathNotFound", new_string( parent ) ) );
    dest = join_path( full_path( parent ), name );
    ext = path_extension( dest );
    if (!*ext) dest = format( L"%s.zip", dest );
    else if (!same( ext, L".zip" ))
        archive_error( L"System.IO.IOException", L"InvalidArgument", L"NotSupportedArchiveFileExtension",
                       new_string( ext ), format( L"%s is not a supported archive file format. .zip is the only "
                                                  L"supported archive file format.", ext ) );
    exists = GetFileAttributesW( dest ) != INVALID_FILE_ATTRIBUTES && !is_directory( dest );
    if (exists && !update && !force)
        archive_error( L"System.IO.IOException", L"InvalidArgument", L"ArchiveFileExists", new_string( dest ),
                       format( L"The archive file %s already exists. Use the -Update parameter to update the existing "
                               L"archive file or use the -Force parameter to overwrite the existing archive file.",
                               dest ) );
    if (exists && update && GetFileAttributesW( dest ) & FILE_ATTRIBUTE_READONLY)
        archive_error( L"System.IO.IOException", L"InvalidOperation", L"ArchiveFileIsReadOnly", new_string( dest ),
                       format( L"The attributes of the archive file %s is set to 'ReadOnly' hence it cannot be "
                               L"updated. If you intend to update the existing archive file, remove the 'ReadOnly' attribute "
                               L"on the archive file else use -Force parameter to override and create a new archive "
                               L"file.", dest ) );
    if (exists && force) DeleteFileW( dest );
    for (i = 0; i < list->count; i++)
        for (j = 0; j < i; j++)
            if (same( input_path( item( list, i ) ), input_path( item( list, j ) ) ))
                archive_error( L"System.IO.IOException", L"InvalidArgument", L"DuplicatePathFound",
                               item( list, i ), format( L"The input to %s parameter contains a duplicate path '%s'. "
                               L"Provide a unique set of paths as input to %s parameter.", literal ? L"LiteralPath" :
                               L"Path", input_path( item( list, i ) ), literal ? L"LiteralPath" : L"Path" ) );
    for (i = 0; i < list->count; i++)
    {
        struct value *v = item( list, i ), *found;
        WCHAR *s = input_path( v );
        found = resolve_paths( s, literal || v->type == V_OBJECT );
        for (j = 0; j < found->count; j++)
            if (GetFileAttributesW( item( found, j )->s ) == INVALID_FILE_ATTRIBUTES) found->count = 0;
        if (!found->count)
            raise_statement_error( new_error( new_exception( L"System.InvalidOperationException", format(
                L"The path '%s' either does not exist or is not a valid file system path.", s ), NULL ),
                L"InvalidArgument", L"ArchiveCmdletPathNotFound", new_string( s ) ) );
        output_add( resolved, found );
    }
    /* directories first, each with its name as the top of its entries; then the files */
    for (i = 0; i < resolved->count; i++)
    {
        WCHAR *path = item( resolved, i )->s, *top;
        if (!is_directory( path )) continue;
        top = path_parent( path );
        add_directory_items( items, path, wcslen( top ) + (wcslen( top ) == 3 ? 0 : 1), level );
    }
    for (i = files = 0; i < resolved->count; i++)
    {
        WCHAR *path = item( resolved, i )->s;
        if (is_directory( path )) continue;
        add_item( items, path_name( path ), path, level );
        files++;
    }
    if (exists && update && !(old = open_zip( dest, &error ))) constructor_error( error );
    if (items->count && (error = write_zip( dest, old, items, TRUE )))
    {
        if (old) close_zip( old );
        archive_error( L"System.IO.IOException", L"WriteError", L"CompressArchiveWriteError", new_string( dest ),
                       error );
    }
    if (old) close_zip( old );
    if (!items->count) DeleteFileW( dest );
}

/* System.IO.Compression: ZipFile, ZipFileExtensions, ZipArchive and ZipArchiveEntry */

static struct value *archive_get( struct value *obj, const WCHAR *name );
static const struct class archive_class = { L"Entries|Mode", archive_get };

static struct value *entry_get( struct value *obj, const WCHAR *name )
{
    struct value *archive = object_get( obj, L"Archive" );
    struct zip *zip = archive->obj->data;
    const struct zip_entry *e = &zip->entries[obj->obj->num];

    if (same( name, L"FullName" )) return new_string( e->name );
    if (same( name, L"Name" ))
    {
        const WCHAR *p = e->name + wcslen( e->name );
        while (p > e->name && !is_separator( p[-1] )) p--;
        return new_string( p );
    }
    if (same( name, L"Length" )) return new_number( e->size, I_INT64 );
    if (same( name, L"CompressedLength" )) return new_number( e->csize, I_INT64 );
    if (same( name, L"LastWriteTime" ))
    {
        FILETIME ft;
        dos_to_filetime( e->dos_time, &ft );
        return file_date( &ft, FALSE );
    }
    return NULL;
}

static const struct class entry_class = { L"Archive|CompressedLength|FullName|LastWriteTime|Length|Name", entry_get };

static struct value *new_zip_entry( struct value *archive, unsigned int i )
{
    struct value *v = new_object( L"System.IO.Compression.ZipArchiveEntry" );
    struct zip *zip = archive->obj->data;
    v->obj->class = &entry_class;
    v->obj->num = i;
    v->obj->text = zip->entries[i].name;
    object_set( v, L"Archive", archive );
    return v;
}

static struct value *archive_get( struct value *obj, const WCHAR *name )
{
    struct zip *zip = obj->obj->data;
    if (same( name, L"Entries" ))
    {
        struct value *list = new_list( L"System.Collections.ObjectModel.ReadOnlyCollection`1" );
        unsigned int i;
        for (i = 0; i < zip->count; i++) if (!zip->entries[i].deleted) array_add( list, new_zip_entry( obj, i ) );
        return list;
    }
    if (same( name, L"Mode" ))
        return new_enum( find_enumeration( L"System.IO.Compression.ZipArchiveMode" ), zip->mode );
    return NULL;
}

static struct value *new_archive( struct zip *zip )
{
    struct value *v = new_object( L"System.IO.Compression.ZipArchive" );
    v->obj->class = &archive_class;
    v->obj->data = zip;
    zip->added = new_array();
    return v;
}

static struct zip *archive_arg( struct value *v )
{
    if (v->type != V_OBJECT || v->obj->class != &archive_class)
        throw_method( L"System.ArgumentNullException", L"Value cannot be null.\r\nParameter name: source" );
    return v->obj->data;
}

static const WCHAR *extract_to_directory( struct zip *zip, const WCHAR *dest )
{
    unsigned int i;
    dest = full_path( dest );
    if (!create_directories( dest )) return system_message( GetLastError() );
    for (i = 0; i < zip->count; i++)
    {
        BOOL directory;
        WCHAR *path;
        const WCHAR *error;
        if (zip->entries[i].deleted) continue;
        if (!(path = entry_path( dest, zip->entries[i].name, &directory )))
            return L"Extracting Zip entry would have resulted in a file outside the specified destination directory.";
        if (directory) { create_directories( path ); continue; }
        create_directories( path_parent( path ) );
        if ((error = extract_entry( zip, &zip->entries[i], path, FALSE ))) return error;
    }
    return NULL;
}

static void DECLSPEC_NORETURN io_error( const WCHAR *message )
{
    throw_method( wcsstr( message, L"already exists" ) || wcsstr( message, L"outside the specified" ) ?
                  L"System.IO.IOException" : invalid_data, L"%s", message );
}

static void dispose_archive( struct zip *zip )
{
    const WCHAR *error;
    if (zip->disposed) return;
    zip->disposed = TRUE;
    if (zip->mode && (zip->added->count || zip->mode == 1 || zip->count))
    {
        BOOL changed = zip->added->count != 0;
        unsigned int i;
        for (i = 0; i < zip->count; i++) if (zip->entries[i].deleted) changed = TRUE;
        if ((changed || zip->mode == 1) &&
            (error = write_zip( zip->path, zip->mode == 2 && zip->count ? zip : NULL, zip->added, FALSE )))
        {
            close_zip( zip );
            io_error( error );
        }
    }
    close_zip( zip );
}

struct value *archive_method( struct value *obj, const WCHAR *name, struct value **args, unsigned int argc )
{
    if (obj->obj->class == &archive_class)
    {
        struct zip *zip = obj->obj->data;
        if (one_of( name, L"Dispose|Close" )) { dispose_archive( zip ); return &empty_value; }
        if (same( name, L"GetEntry" ) && argc)
        {
            unsigned int i;
            for (i = 0; i < zip->count; i++)
                if (!zip->entries[i].deleted && !wcscmp( zip->entries[i].name, to_string( args[0] ) ))
                    return new_zip_entry( obj, i );
            return null;
        }
    }
    else if (obj->obj->class == &entry_class && same( name, L"Delete" ))
    {
        struct zip *zip = object_get( obj, L"Archive" )->obj->data;
        if (zip->mode != 2)
            throw_method( L"System.NotSupportedException", L"Cannot modify read-only archive." );
        zip->entries[obj->obj->num].deleted = TRUE;
        return &empty_value;
    }
    return NULL;
}

static struct value *open_archive( const WCHAR *path, int mode )
{
    const WCHAR *error = NULL;
    struct zip *zip;
    DWORD attr;

    path = full_path( path );
    attr = GetFileAttributesW( path );
    if (mode == 1 && attr != INVALID_FILE_ATTRIBUTES) throw_method( L"System.IO.IOException",
                                                                    L"The file '%s' already exists.", path );
    if (mode == 0 || (mode == 2 && attr != INVALID_FILE_ATTRIBUTES))
    {
        if (!(zip = open_zip( path, &error ))) io_error( error );
    }
    else
    {
        HANDLE file = CreateFileW( path, GENERIC_WRITE, 0, NULL, CREATE_NEW, 0, NULL );
        WCHAR *message;
        if (file == INVALID_HANDLE_VALUE)
        {
            const WCHAR *exception = file_exception( GetLastError(), path, &message );
            throw_method( exception, L"%s", message );
        }
        CloseHandle( file );
        zip = xalloc( sizeof(*zip) );
        zip->path = xstrdup( path );
        zip->entries = xalloc( sizeof(*zip->entries) );
    }
    zip->mode = mode;
    return new_archive( zip );
}

struct value *archive_static_call( const WCHAR *type, const WCHAR *name, struct value **args, unsigned int argc )
{
    WCHAR *a = argc ? to_string( args[0] ) : NULL, *b = argc > 1 ? to_string( args[1] ) : NULL;
    const WCHAR *error;

    if (same( type, L"System.IO.Compression.ZipFile" ))
    {
        if (same( name, L"OpenRead" ) && argc == 1) return open_archive( a, 0 );
        if (same( name, L"Open" ) && argc >= 2)
            return open_archive( a, convert_to( args[1], L"System.IO.Compression.ZipArchiveMode" )->i );
        if (same( name, L"ExtractToDirectory" ) && argc >= 2)
        {
            struct value *archive = open_archive( a, 0 );
            struct zip *zip = archive->obj->data;
            error = extract_to_directory( zip, b );
            close_zip( zip );
            if (error) io_error( error );
            return &empty_value;
        }
        if (same( name, L"CreateFromDirectory" ) && argc >= 2)
        {
            WCHAR *src = full_path( a ), *dest = full_path( b ), *top;
            int level = argc > 2 ? convert_to( args[2], L"System.IO.Compression.CompressionLevel" )->i : 0;
            BOOL base = argc > 3 && to_bool( args[3] );
            struct value *items = new_array(), *all;
            unsigned int i;
            size_t prefix;

            if (!is_directory( src ))
                throw_method( L"System.IO.DirectoryNotFoundException", L"Could not find a part of the path '%s'.",
                              src );
            if (GetFileAttributesW( dest ) != INVALID_FILE_ATTRIBUTES)
                throw_method( L"System.IO.IOException", L"The file '%s' already exists.", dest );
            top = base ? path_parent( src ) : src;
            prefix = wcslen( top ) + (wcslen( top ) == 3 ? 0 : 1);
            all = list_directory( src, L"*", TRUE, 3 );
            for (i = 0; i < all->count; i++)
            {
                struct file_data *data = item( all, i )->obj->data;
                WCHAR *entry = xstrdup( data->path + prefix ), *p;
                for (p = entry; *p; p++) if (*p == '\\') *p = '/';
                if (!(data->attr.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
                    add_item( items, entry, data->path, level );
                else if (!list_directory( data->path, L"*", FALSE, 3 )->count)
                    add_item( items, format( L"%s/", entry ), NULL, level );
            }
            if (base && !all->count) add_item( items, format( L"%s/", path_name( src ) ), NULL, level );
            if ((error = write_zip( dest, NULL, items, FALSE ))) io_error( error );
            return &empty_value;
        }
    }
    if (same( type, L"System.IO.Compression.ZipFileExtensions" ))
    {
        if (same( name, L"ExtractToFile" ) && argc >= 2 && args[0]->type == V_OBJECT &&
            args[0]->obj->class == &entry_class)
        {
            struct value *archive = object_get( args[0], L"Archive" );
            struct zip *zip = archive->obj->data;
            if (zip->mode == 1) throw_method( L"System.NotSupportedException",
                                              L"Cannot access entries in Create mode." );
            if ((error = extract_entry( zip, &zip->entries[args[0]->obj->num], full_path( b ),
                                        argc > 2 && to_bool( args[2] ) )))
                io_error( error );
            return &empty_value;
        }
        if (same( name, L"ExtractToDirectory" ) && argc >= 2)
        {
            if ((error = extract_to_directory( archive_arg( args[0] ), b ))) io_error( error );
            return &empty_value;
        }
        if (same( name, L"CreateEntryFromFile" ) && argc >= 3)
        {
            struct zip *zip = archive_arg( args[0] );
            WCHAR *source = full_path( b );
            if (!zip->mode) throw_method( L"System.NotSupportedException", L"Cannot modify read-only archive." );
            if (GetFileAttributesW( source ) == INVALID_FILE_ATTRIBUTES)
                throw_method( L"System.IO.FileNotFoundException", L"Could not find file '%s'.", source );
            add_item( zip->added, to_string( args[2] ), source, argc > 3 ?
                      convert_to( args[3], L"System.IO.Compression.CompressionLevel" )->i : 0 );
            {
                struct value *v = new_object( L"System.IO.Compression.ZipArchiveEntry" );
                object_set( v, L"FullName", args[2] );
                object_set( v, L"Name", new_string( path_name( to_string( args[2] ) ) ) );
                object_set( v, L"Archive", args[0] );
                return v;
            }
        }
    }
    return NULL;
}
