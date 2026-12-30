/*
 * Copyright 2007-2023 The SABnzbd-Team (sabnzbd.org)
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.
 */

#ifndef SABCTOOLS_YENC_H
#define SABCTOOLS_YENC_H

/* Must precede Python.h, in every header that includes it */
#define PY_SSIZE_T_CLEAN
#include <Python.h>
#include "structmember.h"


#include <cctype>
#include <string>
#include <utility>
#include <string_view>
#include <charconv>
#include <optional>
#include <deque>
#include <algorithm>

#include "rapidyenc.h"
#include "hash16k.h"

/* Constants */
#define YENC_LINESIZE    128

#define NNTP_CAPABILITIES             101
#define NNTP_ARTICLE                  220
#define NNTP_HEAD                     221
#define NNTP_BODY                     222
#define NNTP_MULTILINE                NNTP_BODY, NNTP_ARTICLE, NNTP_HEAD, NNTP_CAPABILITIES

/* Prevent strange yEnc sizes */
#define YENC_MAX_PART_SIZE (UINT64_C(10) * UINT64_C(1024) * UINT64_C(1024))
#define YENC_MAX_FILE_SIZE (UINT64_C(500) * UINT64_C(1024) * UINT64_C(1024) * UINT64_C(1024))

/* Minimum decoder internal buffer size */
#define YENC_MIN_BUFFER_SIZE 1024
/* How much raw data to process each loop */
#define YENC_CHUNK_SIZE (64*1024)

/*
 * Compact the input ring once the free tail falls below this.
 *
 * The tail is what the caller writes the next read into, so moving the unprocessed
 * remainder to the front is only worth doing when the tail has run down far enough to
 * make the next read small. Doing it on every call costs a memmove per call to buy
 * space that was not needed yet, and it also destroys anything held in the region
 * behind the read pointer - which is where decoded output would live if the decoder
 * ever writes in place.
 *
 * A buffer smaller than this compacts every call, exactly as before.
 */
#define YENC_COMPACT_THRESHOLD YENC_CHUNK_SIZE

/*
 * Staging buffer used when decoding straight to a sink.
 *
 * One per connection, allocated on first use and reused for every article, so
 * streaming costs no per-article allocation at all.
 *
 * Sized to match the caller's input buffer rather than to the size of an article.
 * A single process() call cannot produce more decoded bytes than its input holds -
 * yEnc shrinks slightly - so this absorbs the most any one call can generate, and
 * flushes fall on call boundaries instead of arbitrarily inside them. SABnzbd uses
 * 256 KiB (NNTP_BUFFER_SIZE), which is where this number comes from.
 *
 * Sizing it to hold a whole ~700 KB article instead was the obvious idea and the
 * wrong one. It buys nothing: measured across 64 KiB to 4 MiB, decode CPU is flat
 * from 256 KiB upward, because the yEnc decode dominates and the write syscalls it
 * saves do not register. 1 MiB measured no better than 256 KiB. What it does cost is
 * memory, multiplied by every connection - and 200 connections is not unusual, which
 * at 1 MiB is 200 MB of staging, eating the memory saving that streaming exists to
 * deliver. Below 256 KiB the syscalls do start to show: 64 KiB cost about 9% more
 * decode CPU.
 *
 * It is emphatically not about cache residency. At 200 connections nothing here
 * stays in any level of cache, and a buffer this size already overflows L1 several
 * times over on every article.
 */
#ifndef YENC_STAGING_SIZE
#define YENC_STAGING_SIZE (256*1024)
#endif

/* Functions */
bool yenc_init(PyObject *);
PyObject* yenc_encode(PyObject *, PyObject*);

/*
 * A request that has been sent and whose response has not yet been decoded.
 *
 * Held in the Decoder so responses cannot be paired with the wrong request. The
 * alternative, a queue on the Python side kept in step with this one, has a failure
 * mode where a desync writes one article's bytes into another article's file at a
 * plausible-looking offset - silent corruption that only par2 would catch.
 */
typedef struct {
	PyObject* context; // opaque to us, handed back as NNTPResponse.context
	PyObject* sink;    // FileWriter to stream into, or NULL to build a bytearray
	long long block_size; // split the CRC at multiples of this, 0 for none
	long long max_end;    // offset a streamed body may not pass, 0 for none
	long long part;       // the =ybegin part= the article must carry, 0 for any
	long long size;       // the =ybegin size= that excuses another part, 0 for none
} PendingRequest;

typedef struct {
    PyObject_HEAD

	PyObject* data;
	PyObject* context;
	PyObject* sink;
	// The error the failed write raised, built but not raised so the response can be
	// consumed to its end first. NULL when no write failed.
	PyObject* sink_error;
	// Absolute file offset for the next flush, tracked across staging buffer fills
	long long sink_offset;
	Py_ssize_t bytes_decoded;
	Py_ssize_t bytes_read;
	PyObject* lines;
	PyObject* format;
	PyObject* file_name;
	long long file_size;
	Py_ssize_t part;
	// The part and size given to expect(), 0 for any
	long long expected_part;
	long long expected_size;
	long long part_begin;
	long long part_end;
	long long part_size;
	long long end_size;
	std::optional<uint32_t> crc_expected;
	PyObject* message;
	RapidYencDecoderState state;
	int status_code;
	uint32_t crc;

	bool eof;
	bool body;
	bool has_part;
	bool has_emptyline; // for article requests has the empty line separating headers and body been seen
	bool has_baddata; // invalid line lengths for uu decoding; some data lost
	// A write to the sink failed, so the body was decoded but not kept. Decoding
	// continues regardless: the response has to be consumed to its end or the
	// connection's byte stream is left mid-article.
	bool sink_failed;
	// A body has started; a second one in the same response is discarded
	bool body_started;
	// The body has nowhere to go in the file or is of another part, so nothing of it is kept
	bool unplaced;
	// With a block size, the CRC of each piece of a yEnc body between multiples of it,
	// counted from the start of the file. crc is combined from these as each ends.
	long long block_size;
	// The file offset a body may not pass, 0 for none
	long long max_end;
	uint32_t* pieces;
	Py_ssize_t piece_count;
	Py_ssize_t piece_capacity;
	uint32_t piece_crc;
	long long piece_length;
	bool pieces_dropped;
	// MD5 of the first 16 KiB of a streamed body starting at offset 0
	bool has_md5of16k;
	unsigned char md5of16k[16];
} NNTPResponse;

typedef struct {
	PyObject_HEAD

	std::deque<NNTPResponse*> deque; // completed responses
	std::deque<PendingRequest> pending; // requests sent, responses not yet decoded
	NNTPResponse* response; // current response being worked on
	char* data; // raw input
	Py_ssize_t size; // size of data
	Py_ssize_t consumed; // left position
	Py_ssize_t position; // right position
	// Reused across every response on this connection, so decoding to a sink costs no
	// per-article allocation. Only one response is ever decoded at a time: pipelining
	// happens on the wire, not here.
	char* staging;
	Py_ssize_t staging_size;
	Py_ssize_t staging_used;
	// staging came from the write-behind pool and goes back to it
	bool staging_pooled;
	// Hashing the start of the body being streamed, for NNTPResponse.md5of16k
	bool hashing16k;
	Hash16k hash16k;
} Decoder;

#endif //SABCTOOLS_YENC_H
