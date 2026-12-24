/*
 * Copyright 2007-2026 The SABnzbd-Team (sabnzbd.org)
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

#ifndef SABCTOOLS_FILEWRITER_H
#define SABCTOOLS_FILEWRITER_H

/* Must precede Python.h, in every header that includes it */
#define PY_SSIZE_T_CLEAN
#include <Python.h>
// shared_mutex and shared_lock come from <shared_mutex>, unique_lock from <mutex>, and
// placement new from <new>. libc++ happens to pull the latter two in transitively;
// libstdc++ does not, so all three are named rather than relied on.
#include <atomic>
#include <cstdint>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <string>
#include <utility>
#include <vector>

#if defined(_WIN32) || defined(__CYGWIN__)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
// Otherwise Windows.h defines min/max macros that break std::min/std::max
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <winioctl.h>
typedef HANDLE FileHandle;
typedef std::wstring NativePath;
#define SABCTOOLS_INVALID_HANDLE INVALID_HANDLE_VALUE
#else
#include <unistd.h>
typedef int FileHandle;
typedef std::string NativePath;
#define SABCTOOLS_INVALID_HANDLE (-1)
#endif

/*
 * A file opened for positional writing.
 *
 * The point of owning the descriptor rather than borrowing one is that nothing
 * outside can close it while a write is in flight. Python cannot hand back a
 * descriptor that has since been reused for something else, which is the failure
 * mode that matters here: a stale descriptor does not error, it writes an article
 * into whatever file now holds that number.
 *
 * Concurrency: writes take the lock in shared mode and run at the same time as one
 * another, which is what both platforms allow. pwrite() carries its own offset and
 * touches no shared file position. WriteFile() with an OVERLAPPED offset is
 * positional too, even on a handle that was not opened for overlapped I/O; it
 * disturbs the file pointer, but not the data. Whatever opens or closes the handle
 * takes the lock exclusively, so it waits for writes to drain rather than pulling the
 * handle out from under them.
 *
 * Handles are a limited resource, so past filewriter_set_max_open the least recently
 * used ones with no write in progress are closed. The next use reopens the file, never
 * creating it. Only close() is final.
 */
typedef struct {
    PyObject_HEAD

    // Invalid while closed, by close() or for being idle
    FileHandle handle;
    PyObject *path;
    // Absolute, to reopen the file without the GIL
    NativePath native_path;
    // Guards handle and native_path against changes, not the writes against each other
    std::shared_mutex lock;
    // Not opened yet, or closed by close(), so the handle must not be opened again
    std::atomic<bool> closed;
    // When the handle was last used, as a count of uses of any handle
    std::atomic<uint64_t> last_used;
    // Operations using the handle or about to, which keep it from being closed for being idle
    std::atomic<long> users;
    PyObject *weakreflist;
    // Write-behind writes queued or in progress for this file
    std::atomic<long> pending;
    // Decoder requests and responses streaming into this file
    std::atomic<long> streams;
    // First failure of a write-behind write, or of closing the idle file, refusing later
    // write-behind writes until take_failed()
    std::atomic<unsigned long> async_error;
    std::atomic<bool> async_closed;
    // Offset and length of every write-behind write that failed. The lock also keeps
    // async_error in step with it
    std::mutex failed_lock;
    std::vector<std::pair<long long, Py_ssize_t>> failed;
    // Guarded by the write-behind pool lock: the pool holds a reference to this writer,
    // and a write-behind write failed since the last flush(), failed_ranges(), take_failed() or close()
    bool pool_held;
    bool failure_unreported;
    // Guarded by the write-behind pool lock: the [begin, end) of every queued or running write-behind write
    std::vector<std::pair<long long, long long>> queued;
} FileWriter;

bool filewriter_init(PyObject *);

extern PyObject *SparseUnsupported;

extern PyTypeObject *FileWriterType;

/*
 * Write a whole buffer at an absolute offset, without touching the Python API.
 *
 * Safe to call with the GIL released, which is the point: the decoder writes from
 * inside its own GIL-free section. Failure is reported through the out-parameters and
 * raised by the caller once the GIL is back.
 *
 * ``error_code`` receives errno on POSIX and the Windows error code on Windows.
 */
Py_ssize_t filewriter_write_raw(FileWriter *writer, const char *buffer, Py_ssize_t length, long long offset,
                                bool *was_closed, unsigned long *error_code);

/* Raise the error reported by filewriter_write_raw. Requires the GIL. */
void filewriter_raise(FileWriter *writer, bool was_closed, unsigned long error_code);

/* Take a reference to writer for a stream into it, or do nothing for NULL */
void filewriter_stream_begin(PyObject *writer);

/* Release a reference taken by filewriter_stream_begin, or do nothing for NULL */
void filewriter_stream_end(PyObject *writer);

/* Limit how many files are held open, closing idle ones past it. Requires the GIL. */
PyObject *filewriter_set_max_open(PyObject *, PyObject *);

/* Totals for every write through every FileWriter. Requires the GIL. */
PyObject *filewriter_write_stats(PyObject *, PyObject *, PyObject *);

#endif // SABCTOOLS_FILEWRITER_H
