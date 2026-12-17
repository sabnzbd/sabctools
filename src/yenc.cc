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

#include "yenc.h"
#include "filewriter.h"
#include "writebehind.h"
#include "unlocked_ssl.h"


/* Global objects */

static PyObject* ENCODING_FORMAT_YENC = nullptr;
static PyObject* ENCODING_FORMAT_UU = nullptr;

/* Function definitions */

/**
 * Check if a value matches any of the provided candidates.
 * 
 * Uses C++17 fold expressions to efficiently test equality against
 * a variadic list of values.
 * 
 * @param v Value to test
 * @param ts Variadic list of candidate values to compare against
 * @return true if v equals any of ts; false otherwise
 * 
 * Example: one_of(status, STATUS_SUCCESS, STATUS_OK, STATUS_COMPLETE)
 */
template<typename T, typename... Ts>
constexpr bool one_of(T v, Ts... ts) {
    return ((v == ts) || ...);
}

/**
 * Check whether all characters in a string view fall within a given ASCII range.
 *
 * Primarily used as a fast validation helper for UUEncoded data where the
 * payload section must consist only of printable UU characters.
 *
 * @param sv Input string view to validate.
 * @param lo Lowest allowed ASCII value (inclusive).
 * @param hi Highest allowed ASCII value (inclusive).
 * @return true if every character in sv is between lo and hi (or sv is empty),
 *         false otherwise.
 */
bool all_in_ascii_range(const std::string_view& sv, char lo, char hi) {
    return std::all_of(sv.begin(), sv.end(), [=](unsigned char c) {
        return c >= lo && c <= hi;
    });
}

/**
 * Check whether a string view contains only padding characters used in UUEncode.
 *
 * In UUEncoded lines, any characters after the data payload should be either
 * spaces or backticks. This helper is used when heuristically recognising
 * multipart UU lines by validating the padding section.
 *
 * @param sv Input string view to validate.
 * @return true if sv is empty or consists only of space (' ') and backtick ('`')
 *         characters, false otherwise.
 */
bool only_space_or_backtick(const std::string_view& sv) {
    return std::all_of(sv.begin(), sv.end(), [](unsigned char c) {
        return c == ' ' || c == '`';
    });
}

/**
 * Lightweight prefix check helper used when parsing protocol and yEnc header lines.
 *
 * Behavior:
 * - C++20 and newer: delegates to std::string_view::starts_with for efficiency and clarity.
 * - Pre-C++20: provides a constexpr fallback that compares characters until the
 *   NUL terminator of the C-string prefix or a mismatch is found.
 *
 * Notes:
 * - The prefix parameter must be a NUL-terminated C string.
 * - This function does not allocate and operates only on the views provided.
 *
 * @param sv     Input string view to test.
 * @param prefix NUL-terminated C-string prefix to match at the start of sv.
 * @return true if sv begins with prefix; false otherwise.
 */
#if defined(__cplusplus) && __cplusplus >= 202002L
constexpr bool starts_with(std::string_view sv, const char* prefix) {
    return sv.starts_with(prefix);
}
#else
constexpr bool starts_with(std::string_view sv, const char* prefix) {
    size_t i = 0;
    for (; prefix[i] != '\0'; ++i) {
        if (i >= sv.size() || sv[i] != prefix[i]) return false;
    }
    return true;
}
#endif

/**
 * Extract an integer from a yEnc header line after a specified needle pattern.
 * 
 * @param line The string view to search within
 * @param needle The pattern to search for (e.g., " size="). If empty, starts from beginning
 * @param dest Output parameter to store the extracted integer
 * @return true if extraction succeeded, false otherwise
 * 
 * Example: extract_int("line=123 size=456", " size=", dest) extracts 456
 */
template <typename T>
static inline bool extract_int(std::string_view line, const char* needle, T& dest) {
    std::size_t start = 0;

    // find needle, or start from beginning if empty
    if (needle && *needle) {
        std::size_t pos = line.find(needle);
        if (pos == std::string_view::npos) return false;
        start = pos + strlen(needle);
    }

    // slice the line from start
    line.remove_prefix(start);

    if (line.empty() || line.front() < '0' || line.front() > '9') return false;

    // std::from_chars will automatically stop at first non-digit
    auto [ptr, ec] = std::from_chars(line.data(), line.data() + line.size(), dest);

    return ec == std::errc();
}

/**
 * Parse up to 64 bit representations of a CRC32 hash, discarding the upper 32 bits.
 * This is necessary because some posts have malformed hashes that exceed 32 bits.
 * 
 * @param crc32 String view containing hexadecimal CRC value
 * @return Optional uint32_t with the parsed CRC, or nullopt if parsing fails
 */
std::optional<uint32_t> parse_crc32(std::string_view crc32) {
    if (crc32.empty()) return 0;

    uint64_t value = 0;
    auto [ptr, ec] = std::from_chars(crc32.data(), crc32.data() + crc32.size(), value, 16);

    // Fail if conversion failed
    if (ec != std::errc{}) {
        return std::nullopt;
    }

    return static_cast<uint32_t>(value); // Discard upper 32 bits
}

/**
 * Decode a string to Python Unicode with encoding fallback.
 * 
 * Try UTF-8 first, fall back to Latin-1 for legacy encodings.
 * 
 * This handles filenames and other metadata in yEnc headers that may use
 * non-UTF-8 encodings from older Usenet posts. Latin-1 is used as fallback
 * because it can decode any byte sequence without error.
 * 
 * @param line String view containing the text to decode
 * @return PyObject* Unicode string, or nullptr if all decoding attempts fail
 * 
 * Note: Clears Python errors internally when decoding fails.
 */
static PyObject* decode_utf8_with_fallback(std::string_view line) {
    auto try_decode = [&](auto decoder, const char* errors = nullptr) -> PyObject* {
        PyObject* result = decoder(line.data(), line.size(), errors);
        if (!result) PyErr_Clear();
        return result;
    };

    PyObject* py_str = try_decode(PyUnicode_DecodeUTF8);
    if (!py_str) {
        py_str = try_decode(PyUnicode_DecodeLatin1, "replace");
    }

    return py_str;
}

/**
 * Decode a single UUEncoded character to its 6-bit value.
 *
 * @param c The UUEncoded character (typically in range ' ' to '_', or '`').
 * @return The decoded 6-bit value (0–63), masked to ensure it stays within range.
 */
constexpr unsigned char NNTPResponse_decode_uu_char(const unsigned char c) noexcept {
    return (c == '`') ? 0 : ((c - ' ') & 0x3F);
}

/**
 * Decode UU line length for broken uuencoders by Fredrik Lundh

 * @param c The UUEncoded character (typically in range ' ' to '_', or '`').
 * @return The decoded 6-bit value (0–63), masked to ensure it stays within range.
 */
constexpr unsigned char NNTPResponse_decode_uu_char_workaround(const unsigned char c) noexcept {
    return (((static_cast<unsigned char>(c) - 32) & 63) * 4 + 5) / 3;
}

/**
 * Set the encoding format of the article, replacing any format set before.
 *
 * @param instance The NNTPResponse instance to update
 * @param format ENCODING_FORMAT_YENC or ENCODING_FORMAT_UU
 */
static inline void NNTPResponse_set_format(NNTPResponse* instance, PyObject* format) {
    Py_XSETREF(instance->format, Py_NewRef(format));
}

/**
 * Detect the encoding format of the article by examining a line.
 * Detects yEnc format (lines starting with "=ybegin ") and UUEncode format
 * (60/61 character lines starting with 'M', or "begin " header with octal permissions).
 *
 * @param instance The NNTPResponse instance to update
 * @param line The line to examine for format detection
 */
static inline void NNTPResponse_detect_format(NNTPResponse* instance, std::string_view line) {
    if (!one_of(instance->status_code, NNTP_BODY, NNTP_ARTICLE)) {
        return;
    }

    if (line.empty()) {
        instance->has_emptyline = true;
        return;
    }

    // YEnc detection
    if (starts_with(line, "=ybegin "))
    {
        NNTPResponse_set_format(instance, ENCODING_FORMAT_YENC);
        return;
    }

    // UUEncode detection: 60 or 61 chars, starts with 'M'
    if ((line.size() == 60 || line.size() == 61) && line.front() == 'M') {
        NNTPResponse_set_format(instance, ENCODING_FORMAT_UU);
        return;
    }

    // UUEncode alternative header form: "begin "
    if (starts_with(line, "begin ")) {
        line.remove_prefix(6);

        // Skip leading spaces
        while (!line.empty() && isspace(static_cast<unsigned char>(line.front())))
            line.remove_prefix(1);

        // Extract the next token (permission part)
        size_t perm_len = 0;
        while (perm_len < line.size() && !isspace(static_cast<unsigned char>(line[perm_len])))
            ++perm_len;

        if (perm_len == 0)
            return; // No permission digits found

        const std::string_view perms = line.substr(0, perm_len);

        // Check all characters are between '0' and '7'
        bool all_valid = true;
        for (const char c : perms) {
            if (c < '0' || c > '7') {
                all_valid = false;
                break;
            }
        }

        if (all_valid) {
            NNTPResponse_set_format(instance, ENCODING_FORMAT_UU);
        }
        return;
    }

    // Remove dot stuffing
    if (starts_with(line, "..")) {
        line.remove_prefix(1);
    }

    // Multipart UU with a short final part
    if (line.size() <= 1)
        return;

    // For Article responses only consider after the headers
    if (!(instance->status_code == NNTP_BODY || (instance->status_code == NNTP_ARTICLE && instance->has_emptyline)))
        return;

    const unsigned char first = line.front();
    const size_t n = line.size();

    for (const size_t len : {
            static_cast<size_t>(NNTPResponse_decode_uu_char_workaround(first)),
            static_cast<size_t>(NNTPResponse_decode_uu_char(first))
        })
    {
        if (n < len)
            continue;

        std::string_view body = line.substr(1, len - 1);
        std::string_view padding = line.substr(len);

        if (!all_in_ascii_range(body, 32, 96)) continue;
        if (!only_space_or_backtick(padding)) continue;

        // Probably UU
        NNTPResponse_set_format(instance, ENCODING_FORMAT_UU);
        instance->body = true;
        return;
    }
}

/**
 * Process yEnc header lines (=ybegin, =ypart, =yend) and extract metadata.
 * 
 * @param instance The NNTPResponse instance to update with extracted metadata
 * @param line The header line to process
 * 
 * Handles three types of yEnc headers:
 * - =ybegin: Extracts file size, part number, total parts, and filename
 * - =ypart: Marks start of body and extracts part begin/end positions (converts to 0-based)
 * - =yend: Extracts CRC32 (pcrc32 for multi-part, crc32 for single file)
 */
static inline void NNTPResponse_process_yenc_header(NNTPResponse* instance, std::string_view line) {
    if (starts_with(line, "=ybegin ")) {
        line.remove_prefix(7);
        extract_int(line, " size=", instance->file_size);
        if (instance->file_size > YENC_MAX_FILE_SIZE) {
            instance->file_size = 0;
        }
        if (!extract_int(line, " part=", instance->part)) {
            // Not multi-part, so body starts immediately after =ybegin
            instance->body = true;
            instance->part_begin = 0;
            instance->part_end = instance->file_size;
            instance->part_size = instance->file_size;
        }

        std::string::size_type pos;
	    if ((pos = line.find(" name=")) != std::string::npos) {
	        line.remove_prefix(pos + 6);
            // Strip trailing whitespace/null from filename
            if ((pos = line.find_last_not_of(" \t\r\n\0")) != std::string::npos) {
                Py_XDECREF(instance->file_name);
                instance->file_name = decode_utf8_with_fallback(line.substr(0, pos + 1));
            }
	    }
    } else if (starts_with(line, "=ypart ")) {
        // =ypart signals start of body data in multi-part files
        instance->has_part = true;
        instance->body = true;
        line.remove_prefix(6);
        long long begin = 0, end = 0;
        if (extract_int(line, " begin=", begin) && extract_int(line, " end=", end) && begin > 0 && end >= begin) {
            // Convert from 1-based to 0-based indexing
            instance->part_begin = begin - 1;
            instance->part_end = end;
            instance->part_size = end - begin + 1;
        } else {
            // Reset values; invalid metadata
            instance->part_begin = 0;
            instance->part_end = 0;
            instance->part_size = 0;
        }
    } else if (starts_with(line, "=yend ")) {
        line.remove_prefix(5);
        std::string_view crc32;
        bool crc32_found = false;
        // Multi-part files use pcrc32 (part CRC), single files use crc32
        constexpr std::string_view prefixes[] = { " pcrc32=", " crc32=" };

        for (const auto& prefix : prefixes) {
            auto pos = line.find(prefix, 5);
            if (pos != std::string::npos) {
                crc32 = line.substr(pos + prefix.size());
                crc32_found = true;
                break;
            }
        }

        if (crc32_found) {
            instance->crc_expected = parse_crc32(crc32);
        }

        extract_int(line, " size=", instance->end_size);
	}
}

/**
 * Append a parsed line to the NNTPResponse's collected header/response lines.
 *
 * Used while the encoding format is still UNKNOWN to retain NNTP response
 * lines for diagnostics or higher-level consumers. Lazily allocates the
 * Python list on first use and ignores empty lines.
 *
 * @param instance NNTPResponse instance whose lines list will be appended to.
 * @param line     Line contents without the trailing CRLF.
 * @return 0 on success, or -1 on error
 */
static int NNTPResponse_append_line(NNTPResponse* instance, std::string_view line) {
    if (line.empty())
        return 0; // empty lines are ignored but not a failure

    auto py_str = decode_utf8_with_fallback(line);
    if (!py_str)
        return 0; // lines which fail to decode are ignored

    if (instance->lines == nullptr) {
        instance->lines = PyList_New(0);
        if (!instance->lines) {
            Py_DECREF(py_str);
            return -1;
        }
    }

    if (PyList_Append(instance->lines, py_str) < 0) {
        Py_DECREF(py_str);
        return -1;
    }

    Py_DECREF(py_str);
    return 0;
}

/*
 * GC support. Both these types hold arbitrary Python objects now - the context and the
 * sink handed to Decoder.expect() - so a cycle through them is reachable. d.expect(d)
 * is enough to make one, and without traverse/clear it would never be collected.
 */
static int NNTPResponse_traverse(NNTPResponse* self, visitproc visit, void* arg)
{
    Py_VISIT(self->data);
    Py_VISIT(self->context);
    Py_VISIT(self->sink);
    Py_VISIT(self->sink_error);
    Py_VISIT(self->lines);
    Py_VISIT(self->format);
    Py_VISIT(self->file_name);
    Py_VISIT(self->message);
    return 0;
}

static void NNTPResponse_release_sink(NNTPResponse* self)
{
    PyObject* sink = self->sink;
    self->sink = nullptr;
    filewriter_stream_end(sink);
}

static int NNTPResponse_clear(NNTPResponse* self)
{
    Py_CLEAR(self->data);
    Py_CLEAR(self->context);
    NNTPResponse_release_sink(self);
    Py_CLEAR(self->sink_error);
    Py_CLEAR(self->lines);
    Py_CLEAR(self->format);
    Py_CLEAR(self->file_name);
    Py_CLEAR(self->message);
    return 0;
}

/**
 * Destructor for NNTPResponse objects. Releases Python object references and frees memory.
 *
 * @param self The NNTPResponse instance to deallocate
 */
static void NNTPResponse_dealloc(NNTPResponse* self)
{
    PyObject_GC_UnTrack(self);
    NNTPResponse_clear(self);
    free(self->pieces);
    Py_TYPE(self)->tp_free((PyObject*)self);
}

/*
 * The object handed to Decoder.expect() for the request this response answers.
 *
 * Opaque here: SABnzbd puts its Article in and gets the same object back, which is
 * what lets the pairing live on this side rather than in a parallel Python queue.
 */
static PyObject* NNTPResponse_get_context(NNTPResponse* self, void* closure)
{
    if (!self->context) Py_RETURN_NONE;
    Py_INCREF(self->context);
    return self->context;
}

/**
 * Property getter for the 'data' attribute. Returns the decoded data.
 *
 * @param self The NNTPResponse instance
 * @param closure Unused closure parameter
 * @return bytearray with the decoded data, or None until the response is complete,
 *         when nothing was decoded, or when the body was streamed to a sink
 */
static PyObject* NNTPResponse_get_data(NNTPResponse* self, void* closure)
{
    if (!self->eof || !self->bytes_decoded || self->data == NULL) {
        Py_RETURN_NONE;
    }
    Py_INCREF(self->data);
    return self->data;
}

/**
 * Property getter for the 'file_name' attribute. Returns the filename from yEnc headers.
 * 
 * @param self The NNTPResponse instance
 * @param closure Unused closure parameter
 * @return Unicode string with filename, or None if not found
 */
static PyObject* NNTPResponse_get_file_name(NNTPResponse* self, void *closure)
{
    if (self->file_name == NULL) {
        Py_RETURN_NONE;
    }
    Py_INCREF(self->file_name);
    return self->file_name;
}

/**
 * Property getter for the 'crc' attribute. Returns calculated CRC only if it matches expected.
 * 
 * @param self The NNTPResponse instance
 * @param closure Unused closure parameter
 * @return CRC32 value if valid and matches expected, otherwise None
 */
static PyObject* NNTPResponse_get_crc(NNTPResponse* self, void *closure)
{
    if (self->format == nullptr) {
        Py_RETURN_NONE;
    }

    if (self->format == ENCODING_FORMAT_YENC && (!self->crc_expected.has_value() || self->crc != self->crc_expected.value())) {
        Py_RETURN_NONE;
    }

    if (self->unplaced) {
        Py_RETURN_NONE;
    }

    return PyLong_FromUnsignedLong(self->crc);
}

/**
 * Property getter for the 'block_crcs' attribute: the CRC of each piece of the yEnc
 * body between multiples of the block size given to expect(), counted from the start
 * of the file, covering only the bytes kept. None without a block size, without valid
 * =ypart offsets, where the pieces could not be kept, and for a discarded body.
 */
static PyObject* NNTPResponse_get_block_crcs(NNTPResponse* self, void *closure)
{
    if (self->format != ENCODING_FORMAT_YENC || self->block_size <= 0 || self->pieces_dropped || self->unplaced) {
        Py_RETURN_NONE;
    }

    PyObject* list = PyList_New(self->piece_count);
    if (list == NULL) return NULL;
    for (Py_ssize_t i = 0; i < self->piece_count; i++) {
        PyObject* value = PyLong_FromUnsignedLong(self->pieces[i]);
        if (value == NULL) {
            Py_DECREF(list);
            return NULL;
        }
        PyList_SET_ITEM(list, i, value);
    }
    return list;
}

/*
 * Property getter for the 'md5of16k' attribute: the MD5 of the first 16 KiB of a body
 * streamed to a sink from offset 0, or None
 */
static PyObject* NNTPResponse_get_md5of16k(NNTPResponse* self, void *closure)
{
    if (!self->has_md5of16k) {
        Py_RETURN_NONE;
    }
    return PyBytes_FromStringAndSize(reinterpret_cast<const char*>(self->md5of16k), sizeof(self->md5of16k));
}

/**
 * Property getter for the 'crc_expected' attribute. Returns the CRC from yEnc footer.
 * 
 * @param self The NNTPResponse instance
 * @param closure Unused closure parameter
 * @return Expected CRC32 value from =yend line, or None if not found
 */
static PyObject* NNTPResponse_get_crc_expected(NNTPResponse* self, void *closure)
{
    if (!self->crc_expected.has_value()) {
        Py_RETURN_NONE;
    }
    return PyLong_FromUnsignedLong(self->crc_expected.value());
}

/**
 * Property getter for the 'lines' attribute. Returns NNTP/header lines captured
 * before the encoding format was determined.
 *
 * @param self The NNTPResponse instance
 * @param closure Unused closure parameter
 * @return List of Unicode strings, without \r\n at the end
 */
static PyObject* NNTPResponse_get_lines(NNTPResponse* self, void *closure)
{
    if (self->lines == NULL) {
        Py_RETURN_NONE;
    }
    Py_INCREF(self->lines);
    return self->lines;
}

/**
 * Property getter for the 'format' attribute. Indicates which encoding format
 * was detected for this NNTP response.
 *
 * @param self The NNTPResponse instance
 * @param closure Unused closure parameter
 * @return EncodingFormat IntEnum value for the detected format, or None if
 *         the format has not yet been determined
 */
static PyObject* NNTPResponse_get_format(NNTPResponse* self, void *closure)
{
    if (self->format == NULL) {
        Py_RETURN_NONE;
    }
    Py_INCREF(self->format);
    return self->format;
}

/*
 * Give the decoder a staging buffer if it has none: from the write-behind pool when
 * that is enabled, blocking with the GIL released until one is free, else its own.
 */
static bool Decoder_ensure_staging(Decoder *owner) {
    if (owner->staging) return true;

    if (writebehind_enabled()) {
        char *buffer = writebehind_acquire(false);
        if (!buffer) {
            Py_BEGIN_ALLOW_THREADS;
            buffer = writebehind_acquire(true);
            Py_END_ALLOW_THREADS;
        }
        if (!buffer) {
            PyErr_NoMemory();
            return false;
        }
        owner->staging = buffer;
        owner->staging_size = writebehind_buffer_size();
        owner->staging_pooled = true;
    } else {
        owner->staging = static_cast<char*>(malloc(YENC_STAGING_SIZE));
        if (!owner->staging) {
            PyErr_NoMemory();
            return false;
        }
        owner->staging_size = YENC_STAGING_SIZE;
        owner->staging_pooled = false;
    }
    owner->staging_used = 0;
    return true;
}

/*
 * A failed sink write, recorded without the GIL and turned into sink_error once the
 * GIL is back. Only the first failure of a response is kept.
 */
struct SinkFailure {
    bool failed = false;
    bool was_closed = false;
    unsigned long error_code = 0;
};

/*
 * Hand the staged bytes to the sink and start the buffer over. Called with the GIL
 * released: nothing here touches the Python API. sink_offset carries the absolute
 * position across fills, so a body larger than the staging buffer is written in pieces
 * that still land contiguously.
 *
 * A failed write is not an error for the connection: the response is consumed to its
 * end with the body discarded and reported as sink_failed, so the connection's byte
 * stream stays in step.
 */
static void NNTPResponse_flush_sink_nogil(Decoder *owner, NNTPResponse *instance, SinkFailure &failure) {
    if (instance->sink_failed || instance->unplaced || owner->staging_used == 0) {
        owner->staging_used = 0;
        return;
    }

    // Only kept bytes are staged, so all of it goes out
    const Py_ssize_t length = owner->staging_used;
    owner->staging_used = 0;

    FileWriter *writer = reinterpret_cast<FileWriter *>(instance->sink);
    bool was_closed = false;
    unsigned long error_code = 0;
    Py_ssize_t written = 0;
    if (owner->staging_pooled) {
        error_code = writer->async_error.load(std::memory_order_relaxed);
        was_closed = writer->async_closed.load(std::memory_order_relaxed);
        if (!was_closed && !error_code) {
            std::shared_lock<std::shared_mutex> guard(writer->lock);
            was_closed = writer->handle == SABCTOOLS_INVALID_HANDLE;
        }
        if (!was_closed && !error_code) {
            written = length;
            writebehind_submit(writer, owner->staging, written, static_cast<long long>(instance->sink_offset));
            owner->staging = nullptr;
            owner->staging_size = 0;
            owner->staging_pooled = false;
        }
    } else {
        writebehind_wait_overlapping(writer, static_cast<long long>(instance->sink_offset),
                                     static_cast<long long>(instance->sink_offset) + length);
        written = filewriter_write_raw(writer, owner->staging, length,
                                       static_cast<long long>(instance->sink_offset), &was_closed, &error_code);
    }

    if (was_closed || error_code) {
        instance->sink_failed = true;
        if (!failure.failed) {
            failure.failed = true;
            failure.was_closed = was_closed;
            failure.error_code = error_code;
        }
        return;
    }
    instance->sink_offset += written;
}

/* Build the held sink_error for a write that failed without the GIL. Requires the GIL. */
static void NNTPResponse_raise_sink_failure(NNTPResponse *instance, const SinkFailure &failure) {
    if (!failure.failed || instance->sink_error) return;
    filewriter_raise(reinterpret_cast<FileWriter *>(instance->sink), failure.was_closed, failure.error_code);
#if PY_VERSION_HEX >= SABCTOOLS_PY_HEX(3, 12)
    instance->sink_error = PyErr_GetRaisedException();
#else
    PyObject *error_type = NULL, *error_value = NULL, *error_traceback = NULL;
    PyErr_Fetch(&error_type, &error_value, &error_traceback);
    PyErr_NormalizeException(&error_type, &error_value, &error_traceback);
    Py_XDECREF(error_type);
    Py_XDECREF(error_traceback);
    instance->sink_error = error_value;
#endif
}

/*
 * End the current piece of the body: keep its CRC and fold it into the article's.
 */
static void NNTPResponse_end_piece(NNTPResponse *instance) {
    if (instance->piece_length == 0) return;
    if (instance->piece_count < instance->piece_capacity)
        instance->pieces[instance->piece_count++] = instance->piece_crc;
    else
        instance->pieces_dropped = true;
    instance->crc = rapidyenc_crc_combine(instance->crc, instance->piece_crc, instance->piece_length);
    instance->piece_crc = 0;
    instance->piece_length = 0;
}

/*
 * Fold decoded bytes into the CRC. With a block size the CRC runs per piece, a piece
 * ending at each multiple of the block size. Called without the GIL.
 */
static void NNTPResponse_fold_crc(NNTPResponse *instance, const char *data, Py_ssize_t length) {
    if (instance->block_size <= 0 || instance->pieces_dropped) {
        instance->crc = rapidyenc_crc(data, length, instance->crc);
        return;
    }

    if (instance->pieces == nullptr) {
        // Without valid =ypart offsets the block boundaries are unknown
        if (instance->has_part && instance->part_size == 0) {
            instance->pieces_dropped = true;
            instance->crc = rapidyenc_crc(data, length, instance->crc);
            return;
        }
        long long size = instance->part_size > 0 ? instance->part_size : instance->file_size;
        if (size > YENC_MAX_PART_SIZE) size = YENC_MAX_PART_SIZE;
        instance->piece_capacity = static_cast<Py_ssize_t>(size / instance->block_size + 2);
        instance->pieces = static_cast<uint32_t*>(malloc(instance->piece_capacity * sizeof(uint32_t)));
        if (instance->pieces == nullptr) {
            instance->pieces_dropped = true;
            instance->crc = rapidyenc_crc(data, length, instance->crc);
            return;
        }
    }

    long long position = instance->part_begin + instance->bytes_decoded;
    while (length > 0) {
        const long long to_boundary = instance->block_size - position % instance->block_size;
        const Py_ssize_t take = static_cast<Py_ssize_t>(std::min<long long>(length, to_boundary));
        instance->piece_crc = rapidyenc_crc(data, take, instance->piece_crc);
        instance->piece_length += take;
        data += take;
        length -= take;
        position += take;
        if (position % instance->block_size == 0) {
            NNTPResponse_end_piece(instance);
            // Once the pieces are dropped the rest goes straight into the article's CRC
            if (instance->pieces_dropped) {
                instance->crc = rapidyenc_crc(data, length, instance->crc);
                return;
            }
        }
    }
}

/*
 * Decode one chunk of at most `space` bytes into dst, without the GIL. `produced` is how
 * many of them are kept, at the start of dst. False when done.
 */
static bool NNTPResponse_decode_chunk(NNTPResponse *instance, const char *buf, const Py_ssize_t buf_len,
                                      Py_ssize_t &read, char *dst, const Py_ssize_t space,
                                      Py_ssize_t &produced, RapidYencDecoderEnd &end) {
    // Output never exceeds input, so this chunk fits
    const Py_ssize_t chunk_in = std::min({static_cast<Py_ssize_t>(YENC_CHUNK_SIZE), buf_len - read, space});
    const char *src = buf + read;
    char *out = dst;

    end = rapidyenc_decode_incremental(
        reinterpret_cast<const void **>(&src),
        reinterpret_cast<void **>(&out),
        chunk_in,
        &instance->state
    );

    const Py_ssize_t consumed = src - (buf + read);
    const Py_ssize_t decoded = out - dst;

    // Both write paths keep only what fits: nothing of a body without a place, and
    // nothing past the end the yEnc headers declare or past max_end. The rest is decoded
    // all the same, to stay in step with the stream, and the next chunk overwrites it.
    produced = instance->unplaced ? 0 : decoded;
    long long limit = instance->part_size > 0 ? instance->part_end : 0;
    if (instance->max_end > 0 && (limit == 0 || limit > instance->max_end)) limit = instance->max_end;
    if (limit > 0) {
        const long long room = limit - (instance->part_begin + instance->bytes_decoded);
        produced = static_cast<Py_ssize_t>(std::clamp<long long>(room, 0, produced));
    }
    if (produced > 0) {
        NNTPResponse_fold_crc(instance, dst, produced);
    }
    if (decoded > produced) {
        NNTPResponse_end_piece(instance);
        instance->crc = rapidyenc_crc(dst + produced, decoded - produced, instance->crc);
    }
    read += consumed;
    instance->bytes_decoded += produced;
    return end == RYDEC_END_NONE && (consumed > 0 || decoded > 0);
}

/* Handle how decoding stopped, and end the last piece once the body is over */
static void NNTPResponse_decode_end(NNTPResponse *instance, const RapidYencDecoderEnd end, Py_ssize_t &read) {
    switch (end) {
        case RYDEC_END_NONE:
            if (instance->state == RYDEC_STATE_CRLFEQ) {
                // "\r\n=" at the end of the input may start =yend
                instance->state = RYDEC_STATE_CRLF;
                read -= 1;
            }
            break;
        case RYDEC_END_CONTROL:
            // "\r\n=y": the =yend line
            instance->body = false;
            // Back up to "=y"; CRLFEQ keeps both bytes in this buffer
            read -= 2;
            break;
        case RYDEC_END_ARTICLE:
            // "\r\n.\r\n": read is past the terminator, so the response ends here
            instance->body = false;
            instance->eof = true;
            break;
    }

    if (!instance->body) NNTPResponse_end_piece(instance);
}

/* Hand the MD5 of the start of the body to the response */
static void NNTPResponse_end_hash16k(Decoder *owner, NNTPResponse *instance) {
    hash16k_end(&owner->hash16k, instance->md5of16k);
    instance->has_md5of16k = true;
    owner->hashing16k = false;
}

/*
 * Decode a yEnc body straight into the sink.
 *
 * Same shape as the bytearray path - chunked, CRC folded over what was produced - but
 * the destination is a buffer shared across the connection, flushed whenever it fills
 * and again when the body ends. Nothing is kept once written, so a response costs no
 * memory proportional to its size.
 */
static bool NNTPResponse_decode_yenc_sink(Decoder *owner, NNTPResponse *instance, const char *buf,
                                          const Py_ssize_t buf_len, Py_ssize_t &read) {
    RapidYencDecoderEnd end = RYDEC_END_NONE;
    SinkFailure failure;
    bool no_buffer = false;

    // The GIL is dropped once for all of it - every chunk, flush and write - rather than
    // around each one. Taking it back is not free: while another thread runs Python it
    // can mean waiting out that thread's switch interval, so a release per chunk turns
    // microseconds of decoding into milliseconds of waiting.
    Py_BEGIN_ALLOW_THREADS;
    while (read < buf_len) {
        if (owner->staging_used == owner->staging_size) {
            NNTPResponse_flush_sink_nogil(owner, instance, failure);
        }
        if (!owner->staging) {
            owner->staging = writebehind_acquire(true);
            if (!owner->staging) {
                no_buffer = true;
                break;
            }
            owner->staging_size = writebehind_buffer_size();
            owner->staging_pooled = true;
        }
        Py_ssize_t produced;
        const bool more = NNTPResponse_decode_chunk(instance, buf, buf_len, read, owner->staging + owner->staging_used,
                                                    owner->staging_size - owner->staging_used, produced, end);
        if (owner->hashing16k && produced > 0) {
            const Py_ssize_t hashed = instance->bytes_decoded - produced;
            hash16k_update(&owner->hash16k, owner->staging + owner->staging_used,
                           std::min<Py_ssize_t>(produced, HASH16K_SIZE - hashed));
            if (instance->bytes_decoded >= HASH16K_SIZE) {
                NNTPResponse_end_hash16k(owner, instance);
            }
        }
        owner->staging_used += produced;
        if (!more) break;
    }

    NNTPResponse_decode_end(instance, end, read);
    if (owner->hashing16k && !instance->body) {
        NNTPResponse_end_hash16k(owner, instance);
    }
    // The body is over, so whatever is still staged has to go out now. Leaving it
    // would lose the tail of the article: the buffer belongs to the connection, and
    // the next response resets it.
    //
    // A pooled buffer goes out at the end of every call, so no decoder holds one between reads.
    if (!instance->body || owner->staging_pooled) {
        NNTPResponse_flush_sink_nogil(owner, instance, failure);
    }
    if (owner->staging_pooled && owner->staging_used == 0) {
        writebehind_release(owner->staging);
        owner->staging = nullptr;
        owner->staging_size = 0;
        owner->staging_pooled = false;
    }
    Py_END_ALLOW_THREADS;

    NNTPResponse_raise_sink_failure(instance, failure);
    if (no_buffer) {
        PyErr_NoMemory();
        return false;
    }
    return true;
}

/*
 * Decode into the response's bytearray as far as the input and the buffer allow.
 * Called without the GIL. False when it stopped because the buffer is full: the
 * article holds more data than its headers declared.
 */
static bool NNTPResponse_decode_into(NNTPResponse *instance, const char *buf, const Py_ssize_t buf_len,
                                     Py_ssize_t &read, char *data, const Py_ssize_t capacity,
                                     RapidYencDecoderEnd &end) {
    while (read < buf_len) {
        // Trim the chunk rather than grow: over-allocation is never handed back
        const Py_ssize_t space = capacity - instance->bytes_decoded;
        if (space <= 0) return false;
        Py_ssize_t produced;
        if (!NNTPResponse_decode_chunk(instance, buf, buf_len, read, data + instance->bytes_decoded, space,
                                       produced, end))
            break;
    }
    return true;
}

/*
 * Grow the response's bytearray and pin it again. Requires the GIL. False with an
 * exception set, and the buffer released, when it cannot. A body that would outgrow
 * YENC_MAX_PART_SIZE keeps nothing instead, and the buffer stays pinned.
 */
static bool NNTPResponse_grow(NNTPResponse *instance, Py_buffer &dst_buf, char *&data, Py_ssize_t &capacity,
                              const Py_ssize_t remaining) {
    // The next chunk is the tightest cheap bound on what this response can still
    // produce, since the decoder never writes more bytes than it reads. It may
    // over-shoot when the buffer also holds later responses, but only by less than one
    // chunk.
    const Py_ssize_t needed = instance->bytes_decoded + std::min<Py_ssize_t>(YENC_CHUNK_SIZE, remaining);
    if (needed > YENC_MAX_PART_SIZE) {
        // Larger than any article may be: keep none of it, but read the rest of the body
        // into the same buffer, dropped as it goes, so the connection stays in step and
        // the other requests on it are not affected
        instance->unplaced = true;
        instance->bytes_decoded = 0;
        return true;
    }
    PyBuffer_Release(&dst_buf);
    if (PyByteArray_Resize(instance->data, needed) == -1)
        return false;
    if (PyObject_GetBuffer(instance->data, &dst_buf, PyBUF_WRITABLE) < 0)
        return false;
    data = static_cast<char*>(dst_buf.buf);
    capacity = PyByteArray_GET_SIZE(instance->data);
    return true;
}

/**
 * Decode yEnc-encoded body data in streaming fashion.
 * This is the core decoding function that processes encoded data incrementally.
 *
 * Data from ``buf`` is consumed in fixed-size chunks of ``YENC_CHUNK_SIZE`` bytes.
 * The internal output bytearray is allocated once on first use and then grown
 * only when required, which keeps reallocations to a minimum and avoids large
 * temporary buffers.
 *
 * @param owner The Decoder whose connection this response arrives on
 * @param instance The NNTPResponse with state to maintain across calls
 * @param buf Input buffer containing encoded data
 * @param buf_len Total length of input buffer
 * @param read Input/output parameter tracking position in buffer
 * @return true on success, false on error
 *
 * Key behaviors:
 * - Allocates output buffer on first call based on expected size from headers
 *   and processes input in ``YENC_CHUNK_SIZE`` blocks to limit working set
 * - Uses RapidYenc SIMD decoder with state machine to handle partial data
 * - Updates CRC incrementally as data is decoded
 * - Detects end conditions (control line, article terminator) and adjusts read position
 * - Releases the GIL once for the whole call, taking it back only to grow the buffer
 * - Hands off to NNTPResponse_decode_yenc_sink when the response has a sink
 */
static bool NNTPResponse_decode_yenc(Decoder *owner, NNTPResponse *instance, const char *buf, const Py_ssize_t buf_len, Py_ssize_t &read) {
    // Already at the end of input
    if (read >= buf_len) return true;

    // Streaming to a sink: decode through a buffer shared by every response on this
    // connection and write it out, instead of building a bytearray per article. The
    // sizing rules below do not apply, because nothing here is handed to Python.
    if (instance->sink) {
        if (!Decoder_ensure_staging(owner)) return false;
        return NNTPResponse_decode_yenc_sink(owner, instance, buf, buf_len, read);
    }

    if (instance->data == nullptr) {
        // Allocate output buffer on first decode call
        // Use size from headers, capped at YENC_MAX_PART_SIZE for safety.
        // Size this as tightly as the headers allow: the buffer is handed to the
        // caller as-is and can never be shrunk afterwards, because
        // PyByteArray_Resize only reallocates on a downsize below half the
        // allocation. Anything allocated beyond bytes_decoded is retained for
        // the lifetime of the article.
        long long base = instance->part_size > 0 ? instance->part_size : instance->file_size;
        if (base > YENC_MAX_PART_SIZE)
            base = YENC_MAX_PART_SIZE;
        long long expected = base + 64;  // small margin to see the end of yEnc data

        if (expected < YENC_MIN_BUFFER_SIZE)
            expected = YENC_MIN_BUFFER_SIZE;
        if (expected > YENC_MAX_PART_SIZE)
            expected = YENC_MAX_PART_SIZE;

        instance->data = PyByteArray_FromStringAndSize(nullptr, static_cast<Py_ssize_t>(expected));
        if (!instance->data) {
            return false;
        }
    }

    // Pin buffer once per call
    Py_buffer dst_buf;
    if (PyObject_GetBuffer(instance->data, &dst_buf, PyBUF_WRITABLE) < 0)
        return false;

    char *data_ptr = static_cast<char*>(dst_buf.buf);
    Py_ssize_t capacity = PyByteArray_GET_SIZE(instance->data);

    RapidYencDecoderEnd end = RYDEC_END_NONE;

    // The GIL is dropped once and only taken back when the buffer has to grow, which
    // needs the Python API; see the sink path for why that matters
    bool full;
    do {
        Py_BEGIN_ALLOW_THREADS;
        full = !NNTPResponse_decode_into(instance, buf, buf_len, read, data_ptr, capacity, end);
        Py_END_ALLOW_THREADS;
    } while (full && NNTPResponse_grow(instance, dst_buf, data_ptr, capacity, buf_len - read));

    // A failed grow has already released the buffer and set the exception
    if (full) return false;

    PyBuffer_Release(&dst_buf);

    NNTPResponse_decode_end(instance, end, read);

    return true;
}

/**
 * Decode a single UUEncoded line and update the NNTPResponse's state and data.
 *
 * Adapted (with modifications assisted by AI) from:
 *   UUDECODE - a Win32 utility to uudecode single files
 *   Copyright (C) 1998 Clem Dye
 *   Source: http://www.bastet.com/uue.zip
 *
 * Behavior:
 * - Header detection: on lines starting with "begin ", extracts filename and enters body mode.
 * - Heuristic body detection: if no header yet, treats 60/61-char lines starting with 'M' as body.
 * - End detection: lines starting with "end " or "`" terminate UU decoding.
 * - Body decoding: uses the leading length character followed by groups of 4 printable
 *   characters to reconstruct up to 3 bytes per group, appending to the bytearray.
 * - Storage: lazily allocates/resizes the output bytearray and advances data_position.
 *
 * Notes:
 * - CRC/permissions from UU are not validated here.
 * - Expects a single logical line without trailing CRLF.
 *
 * @param instance The NNTPResponse instance to update.
 * @param line     The current input line (without CRLF).
 * @return true on success, false on allocation/resize failure.
 */
static bool NNTPResponse_decode_uu(NNTPResponse* instance, std::string_view line)
{
    // Allocate or resize bytearray
    if (!instance->data) {
        instance->data = PyByteArray_FromStringAndSize(nullptr, line.size());
        if (!instance->data) {
            return false;
        }
    } else if (PyByteArray_Resize(instance->data, instance->bytes_decoded + line.size()) == -1) {
        return false;
    }

    // Detect 'begin' line and extract filename
    if (!instance->body) {
        if (starts_with(line, "begin ")) {
            line.remove_prefix(6);

            auto trim_while = [](std::string_view& sv, auto pred) {
                while (!sv.empty() && pred(sv.front())) sv.remove_prefix(1);
            };

            trim_while(line, [](const unsigned char c){ return std::isspace(c); }); // skip leading spaces
            trim_while(line, [](const unsigned char c){ return std::isdigit(c); }); // skip permissions
            trim_while(line, [](const unsigned char c){ return std::isspace(c); }); // skip spaces after permissions

            // The rest of the line is the filename, strip trailing whitespace/null
            if (std::string::size_type pos; (pos = line.find_last_not_of(" \t\r\n\0")) != std::string::npos) {
                Py_XDECREF(instance->file_name);
                instance->file_name = decode_utf8_with_fallback(line.substr(0, pos + 1));
            }

            instance->body = true;
            return true;
        }

        // Begin missing but looks like UUEncode: 60 or 61 chars, starts with 'M'
        if ((line.size() == 60 || line.size() == 61) && line.front() == 'M') {
            instance->body = true;
        }
    }

    // Detect 'end' line
    if (instance->body && one_of(line, "`", "end")) {
        instance->body = false;
        instance->file_size = instance->bytes_decoded;
        return true;
    }

    // Decode body lines
    if (instance->body) {
        // Ignore junk
        if (line.empty() || line == "-- " || starts_with(line, "Posted via ")) {
            return true;
        }

        // Remove dot stuffing
        if (starts_with(line, "..")) {
            line.remove_prefix(1);
        }

        std::size_t effLen = NNTPResponse_decode_uu_char(line.front());
        if (effLen > line.size() - 1) {
            // Workaround for broken uuencoders by Fredrik Lundh
            effLen = NNTPResponse_decode_uu_char_workaround(line.front());
            if (effLen > line.size() - 1) {
                // Bad line
                instance->has_baddata = true;
                return true;
            }
        }

        line.remove_prefix(1); // skip length byte
        char* dst = PyByteArray_AsString(instance->data) + instance->bytes_decoded;
        char* dst_start = dst;
        auto it = line.begin();
        const auto end = line.end();

        while (effLen > 0) {
            const auto avail = static_cast<std::size_t>(std::distance(it, end));
            // 2 chars encode 1 byte, so a final group without padding still decodes
            if (avail < 2) break;
            const auto chunk = std::min({effLen, static_cast<std::size_t>(3), avail - 1});
            const unsigned char c0 = NNTPResponse_decode_uu_char(*it++);
            const unsigned char c1 = NNTPResponse_decode_uu_char(*it++);
            unsigned char c2 = 0;

            *dst++ = static_cast<char>(c0 << 2 | c1 >> 4);

            if (chunk > 1) {
                c2 = NNTPResponse_decode_uu_char(*it++);
                *dst++ = static_cast<char>(c1 << 4 | c2 >> 2);
            }

            if (chunk > 2) {
                const unsigned char c3 = NNTPResponse_decode_uu_char(*it++);
                *dst++ = static_cast<char>(c2 << 6 | c3);
            }

            // Only what was produced, or a short final group wraps the unsigned count
            effLen -= chunk;
        }

        // The line declared more bytes than its characters could encode
        if (effLen > 0) instance->has_baddata = true;

        Py_ssize_t produced = dst - dst_start;
        instance->bytes_decoded += produced;
        if (produced > 0) {
            instance->crc = rapidyenc_crc(dst_start, produced, instance->crc);
        }
    }

    return true;
}

/**
 * Extract the next complete line ending with \r\n from the buffer.
 * Used for parsing NNTP and yEnc header/footer lines.
 * 
 * @param buf Input buffer
 * @param buf_len Length of input buffer
 * @param read Input/output parameter tracking current position in buffer
 * @param line Output parameter receiving the line content (without \r\n)
 * @return true if a complete line was found, false if incomplete
 */
bool next_crlf_line(const char* buf, std::size_t buf_len, Py_ssize_t &read, std::string_view &line) {
    if (read + 1 >= static_cast<Py_ssize_t>(buf_len)) return false; // Not enough room for "\r\n"

    const char* start = buf + read;
    const char* end = buf + buf_len;
    const char* line_end = start;

    // Scan for "\r\n"
    while (line_end + 1 < end && !(line_end[0] == '\r' && line_end[1] == '\n')) {
        ++line_end;
    }

    if (line_end + 1 >= end) return false; // No complete "\r\n"

    line = std::string_view(start, line_end - start);
    read = line_end - buf + 2; // Total bytes consumed including \r\n
    return true;
}

/**
 * Main buffer processing function for the streaming decoder.
 * Handles state transitions between line-based parsing and body decoding.
 *
 * @param instance The NNTPResponse instance maintaining state across calls
 * @param buf The buffer to process
 * @param buf_len The length of data in buf to process
 * @return Number of bytes consumed from buffer, or -1 on error
 *
 * Processing flow:
 * 1. If already in body mode, decode yEnc data immediately
 * 2. Otherwise, parse line-by-line:
 *    - Detect NNTP article terminator (".\r\n")
 *    - Parse NNTP status code from first line
 *    - Detect encoding format (yEnc)
 *    - Process yEnc headers (=ybegin, =ypart, =yend)
 *    - Switch to body decoding when =ypart is encountered
 * 3. Return number of bytes processed (may be less than buffer length)
 */
static Py_ssize_t NNTPResponse_decode_buffer(Decoder *owner, NNTPResponse *instance, const char* buf, const Py_ssize_t buf_len) {
    Py_ssize_t read = 0;

    // Resume body decoding if we were in the middle of it
    if (instance->body && instance->format == ENCODING_FORMAT_YENC) {
        if (!NNTPResponse_decode_yenc(owner, instance, buf, buf_len, read)) return -1;
        if (instance->body) return read;  // Still in body, need more data
        if (instance->eof) return read;   // Decoder consumed the article terminator
    }

    // Parse headers and footers line-by-line
    std::string_view line;
    while (next_crlf_line(buf, buf_len, read, line)) {
        if (line == ".") {
            // NNTP article terminator
            instance->eof = true;
            return read;
        }

        if (instance->format == nullptr) {
            if (!instance->status_code && line.length() >= 3) {
                // Store the full command response line
                Py_XDECREF(instance->message);
                instance->message = decode_utf8_with_fallback(line);
                // First line should be NNTP status code (220, 222, 223, etc.)
                if (!extract_int(line, "", instance->status_code)
                    || !one_of(instance->status_code, NNTP_MULTILINE)) {
                    // Single-line response (not ARTICLE/BODY), we're done
                    instance->eof = true;
                    break;
                }
                continue;
            }

            NNTPResponse_detect_format(instance, line);
        }

        if (instance->format == nullptr) {
            // Format is still unknown so record lines
            if (NNTPResponse_append_line(instance, line) < 0)
                return -1;
        } else if (instance->format == ENCODING_FORMAT_YENC) {
            NNTPResponse_process_yenc_header(instance, line);
            if (instance->body) {
                // =ypart was encountered, switch to body decoding
                if (instance->body_started) {
                    // A second body in one response is malformed: its headers would move it
                    // past the range checked for the first, so the rest is discarded
                    instance->unplaced = true;
                } else {
                    // Where the body belongs, straight from its headers. One ending past
                    // max_end does not fit the file, and a streamed one without valid
                    // =ypart offsets has nowhere to go
                    instance->body_started = true;
                    instance->sink_offset = instance->part_begin;
                    instance->unplaced = (instance->max_end > 0 && instance->part_end > instance->max_end) ||
                                         (instance->sink && instance->has_part && instance->part_size == 0);
                    owner->hashing16k = instance->sink && !instance->unplaced && instance->part_begin == 0;
                    if (owner->hashing16k) {
                        hash16k_reset(&owner->hash16k);
                    }
                }
                if (!NNTPResponse_decode_yenc(owner, instance, buf, buf_len, read)) return -1;
                if (instance->body) return read;  // Still decoding, need more data
                if (instance->eof) return read;   // Decoder consumed the article terminator
            }
        } else if (instance->format == ENCODING_FORMAT_UU) {
            if (!NNTPResponse_decode_uu(instance, line)) return -1;
        }
    }

    return read;
}

static inline size_t YENC_MAX_SIZE(size_t len, size_t line_size) {
    size_t ret = len * 2    /* all characters escaped */
        + 2 /* allocation for offset and that a newline may occur early */
#if !defined(YENC_DISABLE_AVX256)
        + 64 /* allocation for YMM overflowing */
#else
        + 32 /* allocation for XMM overflowing */
#endif
    ;
    /* add newlines, considering the possibility of all chars escaped */
    if(line_size == 128) // optimize common case
        return ret + 2 * (len >> 6);
    return ret + 2 * ((len*2) / line_size);
}

PyObject* yenc_encode(PyObject* self, PyObject* Py_input_string)
{
    (void)self;
    PyObject *Py_output_string;
    PyObject *retval = NULL;

    char *input_buffer = NULL;
    char *output_buffer = NULL;
    size_t input_len = 0;
    size_t output_len = 0;
    uint32_t crc;

    // Verify the input is a bytes string
    if(!PyBytes_Check(Py_input_string)) {
        PyErr_SetString(PyExc_TypeError, "Expected bytes");
        return NULL;
    }

    // Initialize buffers and CRC's
    input_len = PyBytes_Size(Py_input_string);
    input_buffer = (char *)PyBytes_AsString(Py_input_string);
    output_buffer = (char *)malloc(YENC_MAX_SIZE(input_len, YENC_LINESIZE));
    if(!output_buffer)
        return PyErr_NoMemory();

    // Free GIL, in case it helps
    Py_BEGIN_ALLOW_THREADS;

    // Encode result
    int column = 0;
    output_len = rapidyenc_encode_ex(YENC_LINESIZE, &column, input_buffer, output_buffer, input_len, 1);
    crc = rapidyenc_crc(input_buffer, input_len, 0);

    // Restore GIL so we can build Python strings
    Py_END_ALLOW_THREADS;

    // Build output string
    Py_output_string = PyBytes_FromStringAndSize((char *)output_buffer, output_len);
    if(Py_output_string)
        retval = Py_BuildValue("(S,L)", Py_output_string, (long long)crc);

    Py_XDECREF(Py_output_string);
    free(output_buffer);
    return retval;
}

static PyObject* NNTPResponse_new(PyTypeObject* type, PyObject* args, PyObject* kwds) {
    auto* instance = reinterpret_cast<NNTPResponse *>(type->tp_alloc(type, 0));
    if (!instance) return nullptr;

    instance->data = nullptr;
    instance->context = nullptr;
    instance->sink = nullptr;
    instance->sink_error = nullptr;
    instance->sink_offset = 0;
    instance->lines = nullptr;
    instance->format = nullptr;
    instance->file_name = nullptr;
    instance->message = nullptr;
    instance->bytes_decoded = 0;
    instance->bytes_read = 0;
    instance->file_size = 0;
    instance->part = 0;
    instance->part_begin = 0;
    instance->part_end = 0;
    instance->part_size = 0;
    instance->end_size = 0;
    instance->crc = 0;
    instance->status_code = 0;
    instance->crc_expected = std::nullopt;
    instance->state = RYDEC_STATE_CRLF;
    instance->eof = false;
    instance->body = false;
    instance->has_part = false;
    instance->has_emptyline = false;
    instance->has_baddata = false;
    instance->sink_failed = false;
    instance->body_started = false;
    instance->unplaced = false;
    instance->block_size = 0;
    instance->max_end = 0;
    instance->pieces = nullptr;
    instance->piece_count = 0;
    instance->piece_capacity = 0;
    instance->piece_crc = 0;
    instance->piece_length = 0;
    instance->pieces_dropped = false;
    instance->has_md5of16k = false;

    return reinterpret_cast<PyObject *>(instance);
}

/**
 * String representation of NNTPResponse for debugging.
 * 
 * @param self The NNTPResponse instance
 * @return Unicode string with decoder state summary
 */
static PyObject* NNTPResponse_repr(NNTPResponse* self)
{
    return PyUnicode_FromFormat(
        "<NNTPResponse: status_code=%d, message=%R, file_name=%R, length=%zd>",
        self->status_code,
        self->message ? self->message : Py_None,
        self->file_name ? self->file_name : Py_None,
        self->bytes_decoded);
}

static PyMemberDef NNTPResponse_members[] = {
    {"status_code", T_INT, offsetof(NNTPResponse, status_code), READONLY, ""},
    {"message", T_OBJECT_EX, offsetof(NNTPResponse, message), READONLY, ""},
    {"file_size", T_LONGLONG, offsetof(NNTPResponse, file_size), READONLY, ""},
    {"part_begin", T_LONGLONG, offsetof(NNTPResponse, part_begin), READONLY, ""},
    {"block_size", T_LONGLONG, offsetof(NNTPResponse, block_size), READONLY,
     PyDoc_STR("The block_size given to Decoder.expect(), 0 for none")},
    {"part_end", T_LONGLONG, offsetof(NNTPResponse, part_end), READONLY, ""},
    {"part_size", T_LONGLONG, offsetof(NNTPResponse, part_size), READONLY, ""},
    {"end_size", T_LONGLONG, offsetof(NNTPResponse, end_size), READONLY, ""},
    {"bytes_read", T_PYSSIZET, offsetof(NNTPResponse, bytes_read), READONLY, ""},
    {"bytes_decoded", T_PYSSIZET, offsetof(NNTPResponse, bytes_decoded), READONLY, ""},
    {"baddata", T_BOOL, offsetof(NNTPResponse, has_baddata), READONLY, ""},
    {"sink_failed", T_BOOL, offsetof(NNTPResponse, sink_failed), READONLY,
     PyDoc_STR("A write to the sink failed, so the decoded body was discarded")},
    {"sink_error", T_OBJECT, offsetof(NNTPResponse, sink_error), READONLY,
     PyDoc_STR("The exception the failed sink write produced, or None")},
    {nullptr, 0, 0, 0, nullptr}
};

static PyGetSetDef NNTPResponse_gets_sets[] = {
    {"data", (getter)NNTPResponse_get_data, NULL, NULL, NULL},
    {"context", (getter)NNTPResponse_get_context, NULL, NULL, NULL},
    {"file_name", (getter)NNTPResponse_get_file_name, NULL, NULL, NULL},
    {"lines", (getter)NNTPResponse_get_lines, NULL, NULL, NULL},
    {"crc", (getter)NNTPResponse_get_crc, NULL, NULL, NULL},
    {"block_crcs", (getter)NNTPResponse_get_block_crcs, NULL, NULL, NULL},
    {"crc_expected", (getter)NNTPResponse_get_crc_expected, NULL, NULL, NULL},
    {"md5of16k", (getter)NNTPResponse_get_md5of16k, NULL, NULL, NULL},
    {"format", (getter)NNTPResponse_get_format, NULL, NULL, NULL},
    {nullptr, nullptr, nullptr, nullptr, nullptr}
};

PyTypeObject NNTPResponseType = {
    PyVarObject_HEAD_INIT(nullptr, 0)
    "sabctools.NNTPResponse",            // tp_name
    sizeof(NNTPResponse),                // tp_basicsize
    0,                                   // tp_itemsize
    (destructor)NNTPResponse_dealloc,    // tp_dealloc
    0,                                   // tp_vectorcall_offset
    nullptr,                             // tp_getattr
    nullptr,                             // tp_setattr
    nullptr,                             // tp_as_async
    (reprfunc)NNTPResponse_repr,         // tp_repr
    nullptr,                             // tp_as_number
    nullptr,                             // tp_as_sequence
    nullptr,                             // tp_as_mapping
    nullptr,                             // tp_hash
    nullptr,                             // tp_call
    nullptr,                             // tp_str
    nullptr,                             // tp_getattro
    nullptr,                             // tp_setattro
    nullptr,                             // tp_as_buffer
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC, // tp_flags
    PyDoc_STR("NNTPResponse"),           // tp_doc
    (traverseproc)NNTPResponse_traverse, // tp_traverse
    (inquiry)NNTPResponse_clear,         // tp_clear
    nullptr,                             // tp_richcompare
    0,                                   // tp_weaklistoffset
    nullptr,                             // tp_iter
    nullptr,                             // tp_iternext
    nullptr,                             // tp_methods
    NNTPResponse_members,                // tp_members
    NNTPResponse_gets_sets,              // tp_getset
    nullptr,                             // tp_base
    nullptr,                             // tp_dict
    nullptr,                             // tp_descr_get
    nullptr,                             // tp_descr_set
    0,                                   // tp_dictoffset
    nullptr,                             // tp_init
    PyType_GenericAlloc,                 // tp_alloc
    NNTPResponse_new,                    // tp_new
};

/**
 * Buffer protocol getbuffer implementation for Decoder.
 *
 * Exposes the Decoder's internal storage as a writable, contiguous
 * bytes buffer so callers can fill it directly (e.g. via memoryviews
 * or I/O APIs). The buffer is the free tail of the internal array,
 * from ``self->position`` to ``self->size``.
 *
 * @param self Decoder instance whose internal buffer is being exported
 * @param view Filled-in Py_buffer describing the exported memory
 * @param flags Standard buffer protocol request flags
 * @return 0 on success, or -1 with an exception set on error
 */
static int Decoder_getbuffer(Decoder* self, Py_buffer *view, int flags)
{
    return PyBuffer_FillInfo(
        view,
        reinterpret_cast<PyObject *>(self),
        self->data + self->position,
        self->size - self->position,
        0,
        flags);
}

static PyBufferProcs Decoder_bufferprocs = {
    (getbufferproc)Decoder_getbuffer,
    nullptr
};

static PyObject* Decoder_iter(Decoder *self)
{
    Py_INCREF(self);
    return (PyObject*)self;
}

static PyObject* Decoder_iternext(Decoder *self)
{
    if (self->deque.empty()) {
        return NULL;
    }

    NNTPResponse* item = self->deque.front();
    self->deque.pop_front();

    // Transfer ownership from deque to Python.
    return reinterpret_cast<PyObject*>(item);
}

static int Decoder_init(Decoder *self, PyObject *args, PyObject *kwds)
{
    // __init__ may be called more than once. This object is not reinitializable.
    if (self->data != nullptr) {
        PyErr_SetString(PyExc_RuntimeError, "Decoder cannot be reinitialized");
        return -1;
    }

    Py_ssize_t size;
    if (!PyArg_ParseTuple(args, "n", &size))
        return -1;

    if (size < YENC_MIN_BUFFER_SIZE)
        size = YENC_MIN_BUFFER_SIZE;
    if (size > YENC_MAX_PART_SIZE)
        size = YENC_MAX_PART_SIZE;

    self->data = static_cast<char*>(malloc(size));
    if (!self->data) {
        PyErr_NoMemory();
        return -1;
    }

    self->size = size;
    self->consumed = 0;
    self->position = 0;

    return 0;
}

static PyObject* Decoder_new(PyTypeObject* type, PyObject* args, PyObject* kwds)
{
    auto* self = reinterpret_cast<Decoder *>(type->tp_alloc(type, 0));
    if (!self) return NULL;

    new (&self->deque) std::deque<NNTPResponse*>();
    new (&self->pending) std::deque<PendingRequest>();
    self->response = nullptr;
    self->data = nullptr;
    self->size = 0;
    self->consumed = 0;
    self->position = 0;
    self->staging = nullptr;
    self->staging_size = 0;
    self->staging_used = 0;
    self->staging_pooled = false;
    self->hashing16k = false;

    return reinterpret_cast<PyObject *>(self);
}

static int Decoder_traverse(Decoder *self, visitproc visit, void* arg)
{
    for (NNTPResponse* item : self->deque)
        Py_VISIT(item);
    Py_VISIT(self->response);
    for (PendingRequest& request : self->pending) {
        Py_VISIT(request.context);
        Py_VISIT(request.sink);
    }
    return 0;
}

static void Decoder_drop_pending(Decoder *self)
{
    for (PendingRequest& request : self->pending) {
        Py_XDECREF(request.context);
        filewriter_stream_end(request.sink);
    }
    self->pending.clear();
}

static int Decoder_clear(Decoder *self)
{
    for (NNTPResponse* item : self->deque)
        Py_XDECREF(item);
    self->deque.clear();
    Py_CLEAR(self->response);
    Decoder_drop_pending(self);
    return 0;
}

static void Decoder_dealloc(Decoder *self)
{
    PyObject_GC_UnTrack(self);
    Decoder_clear(self);
    self->deque.~deque();
    self->pending.~deque();
    free(self->data);
    if (self->staging_pooled) {
        writebehind_release(self->staging);
    } else {
        free(self->staging);
    }
    Py_TYPE(self)->tp_free((PyObject*)self);
}

/**
 * Boolean protocol implementation for Decoder.
 *
 * Returns true if there are any queued NNTPResponse objects in the
 * internal deque, and false otherwise. This allows Decoder instances
 * to be used in boolean contexts (e.g. if decoder:) in the same way
 * as other Python collection types.
 *
 * @param self Decoder instance whose truth value is being queried.
 * @return 1 if the internal deque is non-empty, 0 otherwise.
 */
static int Decoder_nb_bool(Decoder *self)
{
    if (!self->deque.empty()) {
        return 1;
    }

    return 0;
}

/**
 * Sequence protocol length implementation for Decoder.
 *
 * Reports the number of queued NNTPResponse objects currently stored
 * in the internal deque, making len(decoder) behave like other Python
 * collection types that expose their logical size via __len__.
 *
 * @param self Decoder instance whose length is being queried.
 * @return Number of queued NNTPResponse objects as a Py_ssize_t.
 */
static Py_ssize_t Decoder_len(Decoder *self)
{
    return static_cast<Py_ssize_t>(self->deque.size());
}

Py_ssize_t Decoder_decode(Decoder *self, const char* data, const Py_ssize_t size) {
    auto instance = self->response;
    if (!instance) {
        instance = reinterpret_cast<NNTPResponse *>(PyObject_CallObject(reinterpret_cast<PyObject *>(&NNTPResponseType), NULL));
        if (!instance) return -1;
        self->response = instance;

        // Responses come back in the order the requests went out, so the front of the
        // queue belongs to this one. Absent when the caller never used expect(), which
        // leaves context and sink unset and decoding unchanged.
        if (!self->pending.empty()) {
            PendingRequest request = self->pending.front();
            self->pending.pop_front();
            // References are transferred from the queue
            instance->context = request.context;
            instance->sink = request.sink;
            instance->block_size = request.block_size;
            instance->max_end = request.max_end;
        }
        // Defensive, and deliberately so. A response that ran to the end of its body
        // has already flushed, so this is normally a no-op - but tp_clear drops a
        // part-decoded response without one, and carrying those bytes into the next
        // article would write them at the next article's offset. Silent corruption
        // that only par2 would notice, for the sake of one store.
        self->staging_used = 0;
    }

    return NNTPResponse_decode_buffer(self, instance, data, size);
}

/*
 * Advance decoding for data newly written into the internal buffer.
 *
 * The bytes are written either by external code through the buffer protocol
 * (for example socket.recv_into, followed by Decoder.process), or by
 * Decoder.recv directly. ``length`` is how many newly written bytes to process.
 *
 * The method consumes up to ``length`` bytes starting at the current
 * ``self->position`` from the internal buffer, feeding them into the NNTP
 * state machine and yEnc/UU decoders. Completed NNTPResponse objects are
 * queued on the decoder and can be retrieved by iterating the Decoder.
 *
 * @param self Decoder instance whose internal buffer has been filled
 * @param length How many bytes of newly available data to process
 * @return true on success, false with an exception set on error
 */
static bool Decoder_process_length(Decoder *self, Py_ssize_t length)
{
    if (length <= 0) {
        PyErr_SetString(PyExc_ValueError, "length is <= 0");
        return false;
    }

    if (self->position + length > self->size) {
        PyErr_SetString(PyExc_ValueError, "length exceeds buffer size");
        return false;
    }

    self->position += length;

    while (self->position > self->consumed) {
        auto read = Decoder_decode(
            self,
            self->data + self->consumed,
            self->position - self->consumed
        );
        if (read == -1) return false;

        self->consumed += read;
        self->response->bytes_read += read;

        const Py_ssize_t unprocessed = self->position - self->consumed;

        // Case 1: EOF for the current decoder
        if (self->response->eof) {
            if (self->response->bytes_decoded && self->response->data) {
                // Adjust the Python-size of the bytearray-object
                // This will only do a real resize if the data shrunk by half, so never in our case!
                // Resizing a bytes object always does a real resize, so more costly
                PyByteArray_Resize(self->response->data, self->response->bytes_decoded);
            }

            // Push completed decoder
            NNTPResponse_release_sink(self->response);
            self->deque.push_back(self->response);
            self->response = nullptr;

            // More data to consume which may result in another EOF
            if (unprocessed > 0) {
                continue;
            }
        }

        // Case 2, and the tail of case 1: rewind the ring, but only once the free tail
        // has run down.
        //
        // The caller writes its next read into [position, size) and that tail is what
        // the buffer protocol exports, so rewinding buys nothing until the tail is
        // small enough to make the next read small. Deferring it leaves the consumed
        // bytes in front of the read pointer untouched between calls, which is the
        // property the decoder needs if it is ever to write decoded output in place
        // rather than into a separate staging buffer.
        //
        // Note this covers the unprocessed == 0 case too, which is the common one on a
        // yEnc stream: the decoder carries partial lines in its own state rather than
        // leaving them in the buffer, so the memmove below almost never runs, and it
        // was the free rewind - not the move - that reset the ring on every call.
        if (self->size - self->position < YENC_COMPACT_THRESHOLD) {
            if (unprocessed > 0) {
                memmove(self->data, self->data + self->consumed, unprocessed);
            }
            self->position = unprocessed;
            self->consumed = 0;
        }
        break;
    }

    return true;
}

/* Decoder.process(length) */
static PyObject* Decoder_process(Decoder *self, PyObject *arg)
{
    Py_ssize_t length = PyLong_AsSsize_t(arg);
    if (length == -1 && PyErr_Occurred()) {
        return NULL;
    }
    if (!Decoder_process_length(self, length)) return NULL;
    Py_RETURN_NONE;
}

/*
 * Read what a non-blocking socket has ready, up to the free space, and process it. Takes
 * a socket.socket or an ssl.SSLSocket, and needs OpenSSL linked. Returns the bytes read,
 * 0 when the peer closed. A "nothing ready" error is only raised when nothing was read,
 * any other error also after a read, as it ends the connection.
 */
static PyObject* Decoder_recv(Decoder *self, PyObject *sock)
{
    // Otherwise an SSLSocket, also a socket.socket, would be read as a plain socket
    if (!openssl_linked) {
        PyErr_SetString(PyExc_OSError, "Failed to link with OpenSSL");
        return NULL;
    }

    const bool tls = is_unlocked_ssl_socket(sock);
    if (!tls) {
        if (!is_socket(sock)) {
            PyErr_Format(PyExc_TypeError, "recv() needs a socket.socket or an ssl.SSLSocket, not %s",
                         Py_TYPE(sock)->tp_name);
            return NULL;
        }
    }
    // Once per call, not per read
    if (require_nonblocking(sock) < 0) return NULL;

    // One read into the free space, so a busy connection cannot hold up the select() round
    const Py_ssize_t space = self->size - self->position;
    if (space <= 0) {
        PyErr_SetString(PyExc_BufferError, "No space left in buffer");
        return NULL;
    }

    int ssl_pending = 0;
    Py_ssize_t n;
    if (tls) {
        n = unlocked_ssl_read(sock, self->data + self->position, space, &ssl_pending);
    } else {
        n = socket_read(sock, self->data + self->position, space);
    }
    if (n < 0) return NULL;
    if (n == 0) return PyLong_FromSsize_t(0); // Peer closed
    if (!Decoder_process_length(self, n)) return NULL;
    Py_ssize_t total = n;

    // Then what OpenSSL already decrypted: it needs no socket read, and select() would not report it.
    // Usually one pass, as processing rewinds the buffer once less than YENC_COMPACT_THRESHOLD is
    // free, more than a TLS record. A smaller buffer, or undecoded data filling it, takes more.
    while (ssl_pending > 0) {
        const Py_ssize_t room = std::min<Py_ssize_t>(self->size - self->position, ssl_pending);
        if (room <= 0) break;
        n = unlocked_ssl_read(sock, self->data + self->position, room, &ssl_pending);
        if (n < 0) {
            // Nothing more to read right now; anything else ends the connection
            if (!is_ssl_want_error()) return NULL;
            PyErr_Clear();
            break;
        }
        if (n == 0) break;
        if (!Decoder_process_length(self, n)) return NULL;
        total += n;
    }
    return PyLong_FromSsize_t(total);
}

/*
 * Record that a request has gone out, so its response can be paired with it.
 *
 * ``context`` is returned untouched as NNTPResponse.context. ``sink`` is an optional
 * FileWriter: when given, the decoded body is streamed into it at the offset the yEnc
 * headers declare instead of being collected into a bytearray, and response.data is
 * left as None.
 *
 * ``max_end`` bounds every body to the file: when the =ypart range ends beyond it, the
 * body is discarded, and no body keeps bytes past it or past its own range, on either
 * write path. None or 0 means no bound. ``block_size`` and ``max_end`` are keyword-only.
 *
 * Calls must be in the order the requests were sent. Nothing here can check that, but
 * keeping the queue on this side means it cannot drift against the responses the way
 * a second queue in Python could.
 */
static PyObject* Decoder_expect(Decoder *self, PyObject *args, PyObject *kwds)
{
    static const char* kwlist[] = {"context", "sink", "block_size", "max_end", NULL};
    PyObject* context = nullptr;
    PyObject* sink = nullptr;
    PyObject* block_size_arg = Py_None;
    PyObject* max_end_arg = Py_None;

    if (!PyArg_ParseTupleAndKeywords(args, kwds, "O|O$OO:expect", (char**)kwlist, &context, &sink, &block_size_arg, &max_end_arg))
        return NULL;

    // None, like 0, means no split
    long long block_size = 0;
    if (block_size_arg != Py_None) {
        block_size = PyLong_AsLongLong(block_size_arg);
        if (block_size == -1 && PyErr_Occurred()) return NULL;
        if (block_size < 0) {
            PyErr_SetString(PyExc_ValueError, "block_size must not be negative");
            return NULL;
        }
    }

    // None, like 0, means no bound
    long long max_end = 0;
    if (max_end_arg != Py_None) {
        max_end = PyLong_AsLongLong(max_end_arg);
        if (max_end == -1 && PyErr_Occurred()) return NULL;
        if (max_end < 0) {
            PyErr_SetString(PyExc_ValueError, "max_end must not be negative");
            return NULL;
        }
    }

    if (sink == Py_None) sink = nullptr;

    // Checked rather than duck-typed: the write happens from C with the GIL released,
    // so it needs the real structure, not an object that merely has a write method
    if (sink && !PyObject_TypeCheck(sink, &FileWriterType)) {
        PyErr_Format(PyExc_TypeError, "sink must be a FileWriter or None, not %s", Py_TYPE(sink)->tp_name);
        return NULL;
    }

    PendingRequest request;
    request.context = context;
    request.sink = sink;
    request.block_size = block_size;
    request.max_end = max_end;
    Py_XINCREF(request.context);
    filewriter_stream_begin(request.sink);
    self->pending.push_back(request);

    Py_RETURN_NONE;
}

/* Drop every pending request, for a connection being reset */
static PyObject* Decoder_clear_expected(Decoder *self, PyObject *Py_UNUSED(ignored))
{
    Decoder_drop_pending(self);
    Py_RETURN_NONE;
}

/*
 * Requests whose responses have not been handed to the caller yet.
 *
 * Counts three things, because a request stays in flight until its response has been
 * delivered: responses finished but not yet iterated, the one currently arriving, and
 * requests with nothing received at all. The middle one matters - the pending entry is
 * taken as soon as the first byte of a response shows up, so counting only untouched
 * requests reports a pipelined connection as idle while it is still receiving, and the
 * caller stops reading from it.
 */
static Py_ssize_t Decoder_in_flight(Decoder *self)
{
    return static_cast<Py_ssize_t>(self->deque.size()) + (self->response ? 1 : 0) +
           static_cast<Py_ssize_t>(self->pending.size());
}

static PyObject* Decoder_get_expected(Decoder *self, void* closure)
{
    return PyLong_FromSsize_t(Decoder_in_flight(self));
}

/*
 * Contexts of the requests still waiting for a response, oldest first.
 *
 * The caller needs these for more than pairing: to name the article a connection is
 * currently fetching, and to hand every outstanding article back to the queue when a
 * connection is reset. Exposing them here is what lets the request queue exist only
 * once, instead of being mirrored on the Python side.
 */
static PyObject* Decoder_get_pending(Decoder *self, void* closure)
{
    PyObject* result = PyTuple_New(Decoder_in_flight(self));
    if (!result) return NULL;

    Py_ssize_t index = 0;

    // Oldest first: finished but not yet collected, then the one arriving now, then
    // those still waiting on their first byte
    for (NNTPResponse* item : self->deque) {
        PyObject* context = item->context ? item->context : Py_None;
        Py_INCREF(context);
        PyTuple_SET_ITEM(result, index++, context);
    }
    if (self->response) {
        PyObject* context = self->response->context ? self->response->context : Py_None;
        Py_INCREF(context);
        PyTuple_SET_ITEM(result, index++, context);
    }
    for (PendingRequest& request : self->pending) {
        PyObject* context = request.context ? request.context : Py_None;
        Py_INCREF(context);
        PyTuple_SET_ITEM(result, index++, context);
    }
    return result;
}

static PyGetSetDef Decoder_getsetters[] = {
    {"expected", (getter)Decoder_get_expected, NULL,
     PyDoc_STR("Requests sent whose responses have not been decoded yet"), NULL},
    {"pending", (getter)Decoder_get_pending, NULL,
     PyDoc_STR("Contexts of the requests still awaiting a response, oldest first"), NULL},
    {NULL}
};

static PyMethodDef Decoder_methods[] = {
    {"process", (PyCFunction)Decoder_process, METH_O, ""},
    {"recv", (PyCFunction)Decoder_recv, METH_O,
     PyDoc_STR("recv(sock)\n\nRead what a non-blocking socket has ready, up to the free space, and process it.")},
    {"expect", (PyCFunction)(void (*)(void))Decoder_expect, METH_VARARGS | METH_KEYWORDS,
     PyDoc_STR("expect(context, sink=None, *, block_size=None, max_end=None)\n\nRecord a sent request and how its response should be handled.")},
    {"clear_expected", (PyCFunction)Decoder_clear_expected, METH_NOARGS,
     PyDoc_STR("clear_expected()\n\nForget every pending request.")},
    {NULL}
};

static PyNumberMethods Decoder_as_number = {
    nullptr,                              // nb_add
    nullptr,                              // nb_subtract
    nullptr,                              // nb_multiply
    nullptr,                              // nb_remainder
    nullptr,                              // nb_divmod
    nullptr,                              // nb_power
    nullptr,                              // nb_negative
    nullptr,                              // nb_positive
    nullptr,                              // nb_absolute
    (inquiry)Decoder_nb_bool,             // nb_bool
};

static PySequenceMethods Decoder_as_sequence = {
    (lenfunc)Decoder_len,                 // sq_length
    nullptr,                              // sq_concat
    nullptr,                              // sq_repeat
    nullptr,                              // sq_item
    nullptr,                              // sq_slice
    nullptr,                              // sq_ass_item
    nullptr,                              // sq_ass_slice
    nullptr,                              // sq_contains
    nullptr,                              // sq_inplace_concat
    nullptr,                              // sq_inplace_repeat
};

PyTypeObject DecoderType = {
    PyVarObject_HEAD_INIT(nullptr, 0)
    "sabctools.Decoder",                  // tp_name
    sizeof(Decoder),                      // tp_basicsize
    0,                                    // tp_itemsize
    (destructor)Decoder_dealloc,          // tp_dealloc
    0,                                    // tp_print
    nullptr,                              // tp_getattr
    nullptr,                              // tp_setattr
    nullptr,                              // tp_compare / tp_reserved
    nullptr,                              // tp_repr
    &Decoder_as_number,                   // tp_as_number
    &Decoder_as_sequence,                 // tp_as_sequence
    nullptr,                              // tp_as_mapping
    nullptr,                              // tp_hash
    nullptr,                              // tp_call
    nullptr,                              // tp_str
    nullptr,                              // tp_getattro
    nullptr,                              // tp_setattro
    &Decoder_bufferprocs,                 // tp_as_buffer
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC, // tp_flags
    PyDoc_STR("Decoder"),                 // tp_doc
    (traverseproc)Decoder_traverse,       // tp_traverse
    (inquiry)Decoder_clear,               // tp_clear
    nullptr,                              // tp_richcompare
    0,                                    // tp_weaklistoffset
    (getiterfunc)Decoder_iter,            // tp_iter
    (iternextfunc)Decoder_iternext,       // tp_iternext
    Decoder_methods,                      // tp_methods
    nullptr,                              // tp_members
    Decoder_getsetters,                   // tp_getset
    nullptr,                              // tp_base
    nullptr,                              // tp_dict
    nullptr,                              // tp_descr_get
    nullptr,                              // tp_descr_set
    0,                                    // tp_dictoffset
    (initproc)Decoder_init,               // tp_init
    PyType_GenericAlloc,                  // tp_alloc
    Decoder_new,                          // tp_new
};

struct EnumEntry {
    const char* name;
    long value;
};

// Create an int enum for a list of entries
static PyObject* create_int_enum(const char* enum_name, const EnumEntry* entries, std::size_t count) {
    if (!enum_name || !entries) return nullptr;

    PyObject* members = PyDict_New();
    if (!members) return nullptr;

    // Range over the entries
    for (std::size_t i = 0; i < count; ++i) {
        const auto& e = entries[i];

        PyObject* value = PyLong_FromLong(e.value);
        if (!value) {
            Py_DECREF(members);
            return nullptr;
        }

        if (PyDict_SetItemString(members, e.name, value) < 0) {
            Py_DECREF(value);
            Py_DECREF(members);
            return nullptr;
        }

        Py_DECREF(value);
    }

    PyObject* enum_module = PyImport_ImportModule("enum");
    if (!enum_module) {
        Py_DECREF(members);
        return nullptr;
    }

    PyObject* enum_obj = PyObject_CallMethod(enum_module, "IntEnum", "(sO)", enum_name, members);

    Py_DECREF(enum_module);
    Py_DECREF(members);

    return enum_obj;
}

bool yenc_init(PyObject *m) {
    if (PyType_Ready(&DecoderType) < 0 ||  PyType_Ready(&NNTPResponseType) < 0) return false;

    rapidyenc_encode_init();
    rapidyenc_decode_init();
    rapidyenc_crc_init();

    // Create EncodingFormat enum
    static EnumEntry encoding_entries[] = {
        {"YENC", 0},
        {"UU", 1}
    };
    PyObject* encoding_enum = create_int_enum("EncodingFormat", encoding_entries, std::size(encoding_entries));
    if (!encoding_enum)
        goto error;

    ENCODING_FORMAT_YENC = PyObject_GetAttrString(encoding_enum, "YENC");
    ENCODING_FORMAT_UU = PyObject_GetAttrString(encoding_enum, "UU");
    if (!ENCODING_FORMAT_YENC || !ENCODING_FORMAT_UU)
        goto error;

    // Add objects to module
    if (PyModule_AddType(m, &DecoderType) < 0)
        goto error;

    if (PyModule_AddType(m, &NNTPResponseType) < 0)
        goto error;

    // Steals reference to encoding_enum
    if (PyModule_AddObject(m, "EncodingFormat", encoding_enum) < 0)
        goto error;

    return true;

error:
    Py_XDECREF(encoding_enum);
    Py_CLEAR(ENCODING_FORMAT_YENC);
    Py_CLEAR(ENCODING_FORMAT_UU);
    return false;
}
