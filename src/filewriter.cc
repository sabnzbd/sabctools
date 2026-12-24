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

#include "filewriter.h"
#include "writebehind.h"

#include <errno.h>
#include <structmember.h>
// memset, for zeroing the OVERLAPPED on Windows
#include <string.h>
#include <algorithm>
#include <chrono>

#if !defined(_WIN32) && !defined(__CYGWIN__)
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#endif

/*
 * Largest single write handed to the OS. WriteFile takes a DWORD, and on POSIX some
 * systems refuse writes above SSIZE_MAX, so a long buffer is written in pieces. The
 * loop that does so is also what absorbs a short write, which raw descriptors are
 * allowed to return at any time.
 */
#define FILEWRITER_MAX_CHUNK ((Py_ssize_t)0x3FFFF000)

/* Totals for every write through every FileWriter */
static struct {
    std::atomic<uint64_t> count;
    std::atomic<uint64_t> bytes;
    std::atomic<uint64_t> nanos;
    std::atomic<uint64_t> max_nanos;
} filewriter_stats;

// Handles held open before idle ones are closed
#define FILEWRITER_MAX_OPEN 32

// Never destroyed, as writer threads can still be writing at exit
struct OpenFiles {
    // Taken after a writer's own lock. The reverse only by try_lock, in close_idle.
    std::mutex lock;
    // Every writer whose handle is open
    std::vector<FileWriter *> writers;
    // Changed under the lock, but read without it to see whether any have to be closed
    std::atomic<size_t> count{0};
    std::atomic<size_t> limit{FILEWRITER_MAX_OPEN};
};
static OpenFiles &open_files = *new OpenFiles();
static std::atomic<uint64_t> use_count{0};

static void filewriter_touch(FileWriter *self) {
    self->last_used.store(use_count.fetch_add(1, std::memory_order_relaxed) + 1, std::memory_order_relaxed);
}

/* Open a path for writing, returning SABCTOOLS_INVALID_HANDLE and the error if that fails */
static FileHandle open_native(const NativePath &path, bool create, unsigned long *error_code) {
#if defined(_WIN32) || defined(__CYGWIN__)
    // Opened directly rather than through msvcrt, so there is a real HANDLE for both
    // the positional writes and the sparse ioctl without a descriptor in between.
    // OPEN_ALWAYS matches O_CREAT without O_TRUNC: create it, or open what is there.
    HANDLE handle = CreateFileW(
        path.c_str(),
        GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL,
        create ? OPEN_ALWAYS : OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        NULL);
    if (handle == INVALID_HANDLE_VALUE) *error_code = (unsigned long)GetLastError();
#else
    int handle;
    do {
        handle = open(path.c_str(), O_WRONLY | O_CLOEXEC | (create ? O_CREAT : 0), 0666);
    } while (handle < 0 && errno == EINTR);
    if (handle < 0) *error_code = (unsigned long)errno;
#endif
    return handle;
}

/*
 * The path as it stays valid when the working directory changes. Returns a new reference,
 * or NULL with an exception set.
 *
 * Joined rather than os.path.abspath(): normalising changes which file a path with ".."
 * after a symlink names, and an absolute path has to work without a working directory.
 */
static PyObject *absolute_path(PyObject *path) {
    PyObject *result = NULL;
    PyObject *directory = NULL;
    PyObject *os = PyImport_ImportModule("os");
    PyObject *os_path = os ? PyObject_GetAttrString(os, "path") : NULL;
    PyObject *is_absolute = os_path ? PyObject_CallMethod(os_path, "isabs", "O", path) : NULL;
    if (is_absolute == Py_True) {
        result = Py_NewRef(path);
    } else if (is_absolute && (directory = PyObject_CallMethod(os, "getcwd", NULL))) {
        result = PyObject_CallMethod(os_path, "join", "OO", directory, path);
    }
    Py_XDECREF(directory);
    Py_XDECREF(is_absolute);
    Py_XDECREF(os_path);
    Py_XDECREF(os);
    return result;
}

static PyObject *FileWriter_new(PyTypeObject *type, PyObject *Py_UNUSED(args), PyObject *Py_UNUSED(kwargs)) {
    FileWriter *self = (FileWriter *)PyType_GenericAlloc(type, 0);
    if (!self) return NULL;
    self->handle = SABCTOOLS_INVALID_HANDLE;
    self->path = NULL;
    // The mutex is a real C++ object inside a C struct, so it has to be constructed
    // and destroyed by hand
    new (&self->lock) std::shared_mutex();
    new (&self->native_path) NativePath();
    new (&self->closed) std::atomic<bool>(true);
    new (&self->last_used) std::atomic<uint64_t>(0);
    new (&self->users) std::atomic<long>(0);
    new (&self->pending) std::atomic<long>(0);
    new (&self->streams) std::atomic<long>(0);
    new (&self->async_error) std::atomic<unsigned long>(0);
    new (&self->async_closed) std::atomic<bool>(false);
    new (&self->failed_lock) std::mutex();
    new (&self->failed) std::vector<std::pair<long long, Py_ssize_t>>();
    new (&self->queued) std::vector<std::pair<long long, long long>>();
    self->pool_held = false;
    self->failure_unreported = false;
    return (PyObject *)self;
}

/* Returns the error, if there is one */
static unsigned long close_native(FileHandle handle) {
#if defined(_WIN32) || defined(__CYGWIN__)
    return CloseHandle(handle) ? 0 : (unsigned long)GetLastError();
#else
    // Not repeated for EINTR, as the descriptor can be gone already
    return close(handle) == 0 || errno == EINTR ? 0 : (unsigned long)errno;
#endif
}

/* Let go of the handle, for the caller to close. Requires open_files.lock and the writer's lock exclusively. */
static FileHandle filewriter_take_handle(FileWriter *self) {
    auto &writers = open_files.writers;
    writers.erase(std::find(writers.begin(), writers.end(), self));
    open_files.count.store(writers.size());
    return std::exchange(self->handle, SABCTOOLS_INVALID_HANDLE);
}

/* Close the handle, if it is open. Requires the writer's lock exclusively. Does not touch the Python API. */
static void filewriter_close_handle(FileWriter *self) {
    FileHandle handle;
    {
        // Even without a handle: close_idle may only just be letting go of this writer
        std::lock_guard<std::mutex> guard(open_files.lock);
        if (self->handle == SABCTOOLS_INVALID_HANDLE) return;
        handle = filewriter_take_handle(self);
    }
    close_native(handle);
}

/* Take ownership of an open handle. Requires the writer's lock exclusively. */
static void filewriter_set_handle(FileWriter *self, FileHandle handle) {
    self->handle = handle;
    filewriter_touch(self);
    std::lock_guard<std::mutex> guard(open_files.lock);
    open_files.writers.push_back(self);
    open_files.count.store(open_files.writers.size());
}

/*
 * Close the least recently used handles past the limit, skipping any in use. Requires
 * that the caller holds no writer's lock.
 *
 * Closing can be slow, so open_files.lock is not held for it. The writer's own lock is,
 * which makes its next use or close() wait, and keeps it alive: deallocating it takes that
 * lock and then open_files.lock, under which it is unlocked here.
 */
static void close_idle() {
    std::unique_lock<std::mutex> guard(open_files.lock);
    while (open_files.writers.size() > open_files.limit.load()) {
        FileWriter *idle = nullptr;
        uint64_t idle_used = 0;
        for (FileWriter *writer : open_files.writers) {
            const uint64_t used = writer->last_used.load(std::memory_order_relaxed);
            if (writer->users.load() || (idle && used >= idle_used) || !writer->lock.try_lock()) continue;
            if (idle) idle->lock.unlock();
            idle = writer;
            idle_used = used;
        }
        if (!idle) return;

        FileHandle handle = filewriter_take_handle(idle);
        guard.unlock();
        if (unsigned long error_code = close_native(handle)) {
            // Some filesystems only report a failed write here
            std::lock_guard<std::mutex> failed_guard(idle->failed_lock);
            unsigned long none = 0;
            idle->async_error.compare_exchange_strong(none, error_code, std::memory_order_relaxed);
        }
        guard.lock();
        idle->lock.unlock();
    }
}

/*
 * Use of a writer's handle, during which it is not closed. Requires that the writer
 * outlives it. Does not touch the Python API.
 */
class HandleUse {
public:
    explicit HandleUse(FileWriter *writer) : writer(writer), guard(writer->lock, std::defer_lock) {
        writer->users.fetch_add(1);
    }

    ~HandleUse() {
        if (guard.owns_lock()) guard.unlock();
        writer->users.fetch_sub(1);
        // This one was skipped while in use
        if (open_files.count.load() > open_files.limit.load()) close_idle();
    }

    HandleUse(const HandleUse &) = delete;
    HandleUse &operator=(const HandleUse &) = delete;

    /*
     * Take the writer's lock shared with its handle open, reopening one closed for being
     * idle. Returns false when the writer is closed or the file cannot be opened.
     */
    bool open(bool *was_closed, unsigned long *error_code) {
        if (lock_open()) return true;
        {
            std::unique_lock<std::shared_mutex> exclusive(writer->lock);
            if (!writer->closed.load(std::memory_order_relaxed) && writer->handle == SABCTOOLS_INVALID_HANDLE) {
                // Never created: a file gone by now was deleted, along with what was written
                FileHandle handle = open_native(writer->native_path, false, error_code);
                if (handle == SABCTOOLS_INVALID_HANDLE) return false;
                filewriter_set_handle(writer, handle);
            }
        }
        close_idle();
        // Not closed for being idle while in use, so only close() can have come in between
        if (lock_open()) return true;
        *was_closed = true;
        return false;
    }

private:
    bool lock_open() {
        guard.lock();
        if (writer->handle != SABCTOOLS_INVALID_HANDLE) {
            filewriter_touch(writer);
            return true;
        }
        guard.unlock();
        return false;
    }

    FileWriter *writer;
    std::shared_lock<std::shared_mutex> guard;
};

/* Raise an error number reported by the OS. Requires the GIL. */
static void raise_os_error(unsigned long error_code, PyObject *path) {
#if defined(_WIN32) || defined(__CYGWIN__)
    PyErr_SetExcFromWindowsErrWithFilenameObject(PyExc_OSError, (int)error_code, path);
#else
    errno = (int)error_code;
    PyErr_SetFromErrnoWithFilenameObject(PyExc_OSError, path);
#endif
}

static int FileWriter_init(FileWriter *self, PyObject *args, PyObject *kwargs) {
    static char *keywords[] = {(char *)"path", NULL};
    PyObject *path_obj = NULL;

    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "O:FileWriter", keywords, &path_obj))
        return -1;

    if (!self->closed.load(std::memory_order_acquire)) {
        PyErr_SetString(PyExc_RuntimeError, "FileWriter is already open");
        return -1;
    }

    // Accepts str, bytes or anything implementing os.PathLike, and always gives a str
    PyObject *fspath = NULL;
    if (!PyUnicode_FSDecoder(path_obj, &fspath)) return -1;

    PyObject *absolute = absolute_path(fspath);
#if defined(_WIN32) || defined(__CYGWIN__)
    wchar_t *encoded = absolute ? PyUnicode_AsWideCharString(absolute, NULL) : NULL;
#else
    PyObject *encoded = absolute ? PyUnicode_EncodeFSDefault(absolute) : NULL;
#endif
    Py_XDECREF(absolute);
    if (!encoded) {
        Py_DECREF(fspath);
        return -1;
    }
#if defined(_WIN32) || defined(__CYGWIN__)
    NativePath native_path(encoded);
    PyMem_Free(encoded);
#else
    NativePath native_path(PyBytes_AsString(encoded));
    Py_DECREF(encoded);
#endif

    FileHandle handle;
    unsigned long error_code = 0;
    Py_BEGIN_ALLOW_THREADS
    handle = open_native(native_path, true, &error_code);
    Py_END_ALLOW_THREADS

    if (handle == SABCTOOLS_INVALID_HANDLE) {
        raise_os_error(error_code, fspath);
        Py_DECREF(fspath);
        return -1;
    }

    bool already_open;
    Py_BEGIN_ALLOW_THREADS
    {
        std::unique_lock<std::shared_mutex> guard(self->lock);
        // Again, as another call can have opened it since
        already_open = !self->closed.load(std::memory_order_relaxed);
        if (!already_open) {
            self->native_path = std::move(native_path);
            filewriter_set_handle(self, handle);
            self->closed.store(false, std::memory_order_release);
        }
    }
    if (already_open) {
        close_native(handle);
    } else {
        close_idle();
    }
    Py_END_ALLOW_THREADS

    if (already_open) {
        Py_DECREF(fspath);
        PyErr_SetString(PyExc_RuntimeError, "FileWriter is already open");
        return -1;
    }
    Py_XDECREF(std::exchange(self->path, fspath));
    return 0;
}

static void FileWriter_dealloc(FileWriter *self) {
    if (self->weakreflist) PyObject_ClearWeakRefs((PyObject *)self);
    Py_BEGIN_ALLOW_THREADS
    writebehind_drain(self);
    {
        std::unique_lock<std::shared_mutex> guard(self->lock);
        filewriter_close_handle(self);
    }
    Py_END_ALLOW_THREADS
    Py_CLEAR(self->path);
    self->native_path.~NativePath();
    self->lock.~shared_mutex();
    self->failed_lock.~mutex();
    self->failed.~vector();
    self->queued.~vector();
    PyTypeObject *type = Py_TYPE((PyObject *)self);
    PyObject_Free(self);
    Py_DECREF((PyObject *)type);
}

/*
 * Write the whole buffer at an absolute offset.
 *
 * The GIL is dropped for the duration, so nothing here may touch the Python API; the
 * buffer is pinned by the caller beforehand and any failure is carried out as an
 * error number and raised once the GIL is back.
 */
Py_ssize_t filewriter_write_raw(FileWriter *writer, const char *buffer, Py_ssize_t length, long long offset,
                                bool *was_closed, unsigned long *error_code) {
    Py_ssize_t written_total = 0;
    *was_closed = false;
    *error_code = 0;

    // Shared: concurrent writes are allowed and are the whole point. Closing the handle
    // takes this exclusively, so it cannot be pulled away mid-write.
    HandleUse use(writer);
    if (!use.open(was_closed, error_code)) return 0;

    std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();

    while (written_total < length) {
        Py_ssize_t remaining = length - written_total;
        if (remaining > FILEWRITER_MAX_CHUNK) remaining = FILEWRITER_MAX_CHUNK;

#if defined(_WIN32) || defined(__CYGWIN__)
        // WriteFile with an OVERLAPPED offset writes positionally even on a handle not
        // opened for overlapped I/O. It shifts the file pointer, which nothing here
        // reads, so no lock is needed to keep writes apart.
        OVERLAPPED overlapped;
        memset(&overlapped, 0, sizeof(overlapped));
        ULARGE_INTEGER position;
        position.QuadPart = (ULONGLONG)(offset + written_total);
        overlapped.Offset = position.LowPart;
        overlapped.OffsetHigh = position.HighPart;

        DWORD written = 0;
        if (!WriteFile(writer->handle, buffer + written_total, (DWORD)remaining, &written, &overlapped)) {
            *error_code = (unsigned long)GetLastError();
            break;
        }
        if (written == 0) {
            *error_code = (unsigned long)ERROR_DISK_FULL;
            break;
        }
        written_total += (Py_ssize_t)written;
#else
        ssize_t written = pwrite(writer->handle, buffer + written_total, (size_t)remaining,
                                 (off_t)(offset + written_total));
        if (written < 0) {
            if (errno == EINTR) continue;
            *error_code = (unsigned long)errno;
            break;
        }
        if (written == 0) {
            // Not documented to happen for a regular file, but looping on it forever
            // would be worse than reporting a full disk
            *error_code = (unsigned long)ENOSPC;
            break;
        }
        written_total += (Py_ssize_t)written;
#endif
    }

    uint64_t elapsed =
        (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started)
            .count();
    filewriter_stats.count.fetch_add(1, std::memory_order_relaxed);
    filewriter_stats.bytes.fetch_add((uint64_t)written_total, std::memory_order_relaxed);
    filewriter_stats.nanos.fetch_add(elapsed, std::memory_order_relaxed);
    uint64_t worst = filewriter_stats.max_nanos.load(std::memory_order_relaxed);
    while (elapsed > worst &&
           !filewriter_stats.max_nanos.compare_exchange_weak(worst, elapsed, std::memory_order_relaxed)) {
    }

    return written_total;
}

void filewriter_raise(FileWriter *writer, bool was_closed, unsigned long error_code) {
    if (was_closed) {
        PyErr_SetString(PyExc_ValueError, "write on closed FileWriter");
        return;
    }
    raise_os_error(error_code, writer->path);
}

static PyObject *FileWriter_write(FileWriter *self, PyObject *args) {
    Py_buffer data;
    long long offset;

    if (!PyArg_ParseTuple(args, "y*L:write", &data, &offset))
        return NULL;

    if (offset < 0) {
        PyBuffer_Release(&data);
        PyErr_SetString(PyExc_ValueError, "offset must not be negative");
        return NULL;
    }

    Py_ssize_t written_total = 0;
    bool was_closed = false;
    unsigned long error_code = 0;

    Py_BEGIN_ALLOW_THREADS
    writebehind_wait_overlapping(self, offset, offset + data.len);
    written_total = filewriter_write_raw(self, (const char *)data.buf, data.len, offset, &was_closed, &error_code);
    Py_END_ALLOW_THREADS

    PyBuffer_Release(&data);

    if (was_closed || error_code) {
        filewriter_raise(self, was_closed, error_code);
        return NULL;
    }
    return PyLong_FromSsize_t(written_total);
}

/*
 * Set the file length, marking it sparse first where the filesystem needs telling.
 *
 * Behaviour matches the older sparse() deliberately, so this stage swaps one for the
 * other without changing what SABnzbd sees. That includes the Windows wart: if the
 * sparse ioctl fails the length is left alone and no error is raised, because a
 * filesystem that cannot do sparse files would otherwise have the full length
 * physically allocated here.
 */
static PyObject *FileWriter_preallocate(FileWriter *self, PyObject *arg) {
    long long length = PyLong_AsLongLong(arg);
    if (length == -1 && PyErr_Occurred()) return NULL;

    if (length < 0) {
        PyErr_SetString(PyExc_ValueError, "length must not be negative");
        return NULL;
    }

    bool was_closed = false;
    bool not_sparse = false;
    unsigned long error_code = 0;

    Py_BEGIN_ALLOW_THREADS
    writebehind_drain(self);
    {
        HandleUse use(self);

        if (use.open(&was_closed, &error_code)) {
#if defined(_WIN32) || defined(__CYGWIN__)
            DWORD bytes_returned;
            if (!DeviceIoControl(self->handle, FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &bytes_returned, NULL)) {
                not_sparse = true;
            } else {
                FILE_END_OF_FILE_INFO info;
                info.EndOfFile.QuadPart = length;
                if (!SetFileInformationByHandle(self->handle, FileEndOfFileInfo, &info, sizeof(info))) {
                    error_code = (unsigned long)GetLastError();
                }
            }
#else
            int result;
            do {
                result = ftruncate(self->handle, length);
            } while (result < 0 && errno == EINTR);
            if (result < 0) {
                error_code = (unsigned long)errno;
            }
#endif
        }
    }
    Py_END_ALLOW_THREADS

    if (was_closed) {
        PyErr_SetString(PyExc_ValueError, "preallocate on closed FileWriter");
        return NULL;
    }
    if (not_sparse) {
        PyErr_SetObject(SparseUnsupported, PyUnicode_FromFormat("%S cannot be stored with holes in it", self->path));
        return NULL;
    }
    if (error_code) {
        raise_os_error(error_code, self->path);
        return NULL;
    }
    Py_RETURN_NONE;
}

/*
 * Close the file. Idempotent, so it is safe from a finally block or twice over.
 *
 * The GIL is dropped before the exclusive lock is taken. Not for deadlock reasons -
 * a writer releases the shared lock before it reaches for the GIL again, so holding
 * the GIL here would still make progress - but because waiting for a multi-megabyte
 * write to drain while holding the GIL would stall every other Python thread in the
 * process for the duration.
 */
static PyObject *FileWriter_close(FileWriter *self, PyObject *Py_UNUSED(ignored)) {
    Py_BEGIN_ALLOW_THREADS
    writebehind_drain(self);
    {
        std::unique_lock<std::shared_mutex> guard(self->lock);
        self->closed.store(true, std::memory_order_release);
        filewriter_close_handle(self);
    }
    Py_END_ALLOW_THREADS
    writebehind_disown(self);
    writebehind_reap();
    Py_RETURN_NONE;
}

/*
 * Wait for every write-behind write to this file, then raise the first that failed.
 *
 * The failure stays recorded, so every later flush() raises it again until take_failed().
 */
static PyObject *FileWriter_flush(FileWriter *self, PyObject *Py_UNUSED(ignored)) {
    Py_BEGIN_ALLOW_THREADS
    writebehind_drain(self);
    Py_END_ALLOW_THREADS
    writebehind_disown(self);
    writebehind_reap();

    unsigned long error_code = self->async_error.load(std::memory_order_relaxed);
    if (error_code) {
        filewriter_raise(self, false, error_code);
        return NULL;
    }
    if (self->async_closed.load(std::memory_order_relaxed)) {
        filewriter_raise(self, true, 0);
        return NULL;
    }
    Py_RETURN_NONE;
}

/*
 * Wait for every write-behind write to this file, then list where those that failed
 * belonged. With take they are forgotten, so the file accepts write-behind writes again.
 */
static PyObject *filewriter_list_failed(FileWriter *self, bool take) {
    std::vector<std::pair<long long, Py_ssize_t>> ranges;
    Py_BEGIN_ALLOW_THREADS
    writebehind_drain(self);
    {
        std::lock_guard<std::mutex> guard(self->failed_lock);
        ranges = self->failed;
        if (take) {
            self->failed.clear();
            self->async_error.store(0, std::memory_order_relaxed);
            self->async_closed.store(false, std::memory_order_relaxed);
        }
    }
    std::sort(ranges.begin(), ranges.end());
    Py_END_ALLOW_THREADS
    writebehind_disown(self);
    writebehind_reap();

    PyObject *result = PyList_New(0);
    if (!result) return NULL;
    size_t i = 0;
    while (i < ranges.size()) {
        long long start = ranges[i].first;
        long long end = start + ranges[i].second;
        for (i++; i < ranges.size() && ranges[i].first <= end; i++) {
            end = std::max(end, ranges[i].first + (long long)ranges[i].second);
        }
        PyObject *range = Py_BuildValue("(LL)", start, end - start);
        if (!range || PyList_Append(result, range) < 0) {
            Py_XDECREF(range);
            Py_DECREF(result);
            return NULL;
        }
        Py_DECREF(range);
    }
    return result;
}

static PyObject *FileWriter_failed_ranges(FileWriter *self, PyObject *Py_UNUSED(ignored)) {
    return filewriter_list_failed(self, false);
}

static PyObject *FileWriter_take_failed(FileWriter *self, PyObject *Py_UNUSED(ignored)) {
    return filewriter_list_failed(self, true);
}

static PyObject *FileWriter_enter(FileWriter *self, PyObject *Py_UNUSED(ignored)) {
    if (self->closed.load(std::memory_order_acquire)) {
        PyErr_SetString(PyExc_ValueError, "FileWriter is closed");
        return NULL;
    }
    return Py_NewRef((PyObject *)self);
}

static PyObject *FileWriter_exit(FileWriter *self, PyObject *Py_UNUSED(args)) {
    return FileWriter_close(self, NULL);
}

/*
 * Current length of the file.
 *
 * Taken from the handle this object owns rather than from the path, so it cannot
 * disagree with the file actually being written. Callers use it to tell an existing
 * file from one they have just created, which decides whether to preallocate.
 */
/*
 * Read the handle under the same shared lock the writes take.
 *
 * close() mutates the handle under the exclusive lock with the GIL released, so
 * holding the GIL is not enough to be safe here: an unlocked read races it. For size
 * that matters in practice and not only formally, because the descriptor could be
 * closed - and reused by an unrelated file - between the check and the call below,
 * which is the failure this class owns its descriptor to rule out.
 */
static PyObject *FileWriter_get_size(FileWriter *self, void *Py_UNUSED(closure)) {
    bool was_closed = false;
    unsigned long error_code = 0;
    long long size = 0;

    Py_BEGIN_ALLOW_THREADS
    {
        HandleUse use(self);

        if (use.open(&was_closed, &error_code)) {
#if defined(_WIN32) || defined(__CYGWIN__)
            LARGE_INTEGER value;
            if (GetFileSizeEx(self->handle, &value)) {
                size = (long long)value.QuadPart;
            } else {
                error_code = (unsigned long)GetLastError();
            }
#else
            struct stat info{};
            if (fstat(self->handle, &info) == 0) {
                size = (long long)info.st_size;
            } else {
                error_code = (unsigned long)errno;
            }
#endif
        }
    }
    Py_END_ALLOW_THREADS

    if (was_closed) {
        PyErr_SetString(PyExc_ValueError, "size of closed FileWriter");
        return NULL;
    }
    if (error_code) {
        filewriter_raise(self, false, error_code);
        return NULL;
    }
    return PyLong_FromLongLong(size);
}

static PyObject *FileWriter_get_closed(FileWriter *self, void *Py_UNUSED(closure)) {
    return PyBool_FromLong(self->closed.load(std::memory_order_acquire));
}

static PyObject *FileWriter_get_in_use(FileWriter *self, void *Py_UNUSED(closure)) {
    return PyBool_FromLong(self->streams.load(std::memory_order_acquire) > 0);
}

void filewriter_stream_begin(PyObject *writer) {
    writebehind_reap();
    if (!writer) return;
    Py_INCREF(writer);
    reinterpret_cast<FileWriter *>(writer)->streams.fetch_add(1, std::memory_order_acq_rel);
}

void filewriter_stream_end(PyObject *writer) {
    if (!writer) return;
    reinterpret_cast<FileWriter *>(writer)->streams.fetch_sub(1, std::memory_order_acq_rel);
    if (!writebehind_adopt(reinterpret_cast<FileWriter *>(writer))) Py_DECREF(writer);
}

/* No lock: path is set once during __init__ and only cleared in dealloc, by which
   point nothing else can hold a reference. close() never touches it. */
static PyObject *FileWriter_get_path(FileWriter *self, void *Py_UNUSED(closure)) {
    if (!self->path) Py_RETURN_NONE;
    Py_INCREF(self->path);
    return self->path;
}

PyObject *filewriter_set_max_open(PyObject *Py_UNUSED(module), PyObject *arg) {
    Py_ssize_t count = PyLong_AsSsize_t(arg);
    if (count == -1 && PyErr_Occurred()) return NULL;
    if (count < 1) {
        PyErr_SetString(PyExc_ValueError, "count must be at least 1");
        return NULL;
    }

    Py_BEGIN_ALLOW_THREADS
    {
        std::lock_guard<std::mutex> guard(open_files.lock);
        open_files.limit.store((size_t)count);
    }
    close_idle();
    Py_END_ALLOW_THREADS
    Py_RETURN_NONE;
}

PyObject *filewriter_write_stats(PyObject *Py_UNUSED(module), PyObject *args, PyObject *kwargs) {
    static const char *keywords[] = {"reset", NULL};
    int reset = 0;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "|p:write_stats", const_cast<char **>(keywords), &reset)) return NULL;

    unsigned long long count, bytes, nanos, max_nanos;
    if (reset) {
        count = filewriter_stats.count.exchange(0, std::memory_order_relaxed);
        bytes = filewriter_stats.bytes.exchange(0, std::memory_order_relaxed);
        nanos = filewriter_stats.nanos.exchange(0, std::memory_order_relaxed);
        max_nanos = filewriter_stats.max_nanos.exchange(0, std::memory_order_relaxed);
    } else {
        count = filewriter_stats.count.load(std::memory_order_relaxed);
        bytes = filewriter_stats.bytes.load(std::memory_order_relaxed);
        nanos = filewriter_stats.nanos.load(std::memory_order_relaxed);
        max_nanos = filewriter_stats.max_nanos.load(std::memory_order_relaxed);
    }
    return Py_BuildValue("{s:K,s:K,s:K,s:K}", "count", count, "bytes", bytes, "nanos", nanos, "max_nanos", max_nanos);
}

static PyObject *FileWriter_repr(FileWriter *self) {
    bool closed = self->closed.load(std::memory_order_acquire);
    return PyUnicode_FromFormat("<sabctools.FileWriter path=%R closed=%s>", self->path ? self->path : Py_None,
                                closed ? "True" : "False");
}

static PyMethodDef FileWriter_methods[] = {
    {"write", (PyCFunction)FileWriter_write, METH_VARARGS,
     PyDoc_STR("write(data, offset) -> int\n\nWrite all of data at an absolute offset, returning the bytes written.")},
    {"preallocate", (PyCFunction)FileWriter_preallocate, METH_O,
     PyDoc_STR("preallocate(length)\n\nSet the file length, marking it sparse first where required.")},
    {"close", (PyCFunction)FileWriter_close, METH_NOARGS,
     PyDoc_STR("close()\n\nClose the file. Idempotent, and waits for writes in flight.")},
    {"flush", (PyCFunction)FileWriter_flush, METH_NOARGS,
     PyDoc_STR("flush()\n\nWait for queued write-behind writes, raising the first that failed.")},
    {"failed_ranges", (PyCFunction)FileWriter_failed_ranges, METH_NOARGS,
     PyDoc_STR("failed_ranges() -> list[tuple[int, int]]\n\nWait for queued write-behind writes, then list the offset and length of\nthose that failed, sorted and merged.")},
    {"take_failed", (PyCFunction)FileWriter_take_failed, METH_NOARGS,
     PyDoc_STR("take_failed() -> list[tuple[int, int]]\n\nLike failed_ranges(), but forgets them, so the file accepts write-behind\nwrites again.")},
    {"__enter__", (PyCFunction)FileWriter_enter, METH_NOARGS, NULL},
    {"__exit__", (PyCFunction)FileWriter_exit, METH_VARARGS, NULL},
    {NULL, NULL, 0, NULL}
};

static PyGetSetDef FileWriter_getset[] = {
    {"closed", (getter)FileWriter_get_closed, NULL, PyDoc_STR("Has the file been closed"), NULL},
    {"in_use", (getter)FileWriter_get_in_use, NULL,
     PyDoc_STR("Is a Decoder request or response still streaming into this file"), NULL},
    {"path", (getter)FileWriter_get_path, NULL, PyDoc_STR("Path the file was opened with"), NULL},
    {"size", (getter)FileWriter_get_size, NULL, PyDoc_STR("Current length of the file in bytes"), NULL},
    {NULL, NULL, NULL, NULL, NULL}
};

static PyMemberDef FileWriter_members[] = {
    {"__weaklistoffset__", T_PYSSIZET, offsetof(FileWriter, weakreflist), READONLY, NULL},
    {NULL, 0, 0, 0, NULL}
};

static PyType_Slot FileWriter_slots[] = {
    {Py_tp_dealloc, (void *)FileWriter_dealloc},
    {Py_tp_repr, (void *)FileWriter_repr},
    {Py_tp_doc, (void *)PyDoc_STR("FileWriter(path)")},
    {Py_tp_methods, FileWriter_methods},
    {Py_tp_members, FileWriter_members},
    {Py_tp_getset, FileWriter_getset},
    {Py_tp_init, (void *)FileWriter_init},
    {Py_tp_new, (void *)FileWriter_new},
    {0, NULL}
};

static PyType_Spec FileWriter_spec = {
    "sabctools.FileWriter",
    sizeof(FileWriter),
    0,
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_IMMUTABLETYPE,
    FileWriter_slots
};

PyTypeObject *FileWriterType = NULL;

PyObject *SparseUnsupported = NULL;

bool filewriter_init(PyObject *m) {
    FileWriterType = (PyTypeObject *)PyType_FromSpec(&FileWriter_spec);
    if (!FileWriterType) return false;
    if (PyModule_AddType(m, FileWriterType) < 0) return false;

    SparseUnsupported = PyErr_NewExceptionWithDoc("sabctools.SparseUnsupported",
                                                  "The filesystem cannot store the file with holes in it.",
                                                  PyExc_OSError, NULL);
    if (!SparseUnsupported) return false;
    if (PyModule_AddObjectRef(m, "SparseUnsupported", SparseUnsupported) < 0) return false;
    return true;
}
