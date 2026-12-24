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

#include "writebehind.h"
#include "yenc.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <thread>
#include <vector>

#if !defined(_WIN32) && !defined(__CYGWIN__)
#include <sys/mman.h>
#endif

namespace {

/* Buffers come straight from the OS, so freeing one always returns its memory */
char *buffer_map() {
#if defined(_WIN32) || defined(__CYGWIN__)
    return static_cast<char *>(VirtualAlloc(NULL, YENC_STAGING_SIZE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
#else
    void *buffer = mmap(nullptr, YENC_STAGING_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return buffer == MAP_FAILED ? nullptr : static_cast<char *>(buffer);
#endif
}

void buffer_unmap(char *buffer) {
    if (!buffer) return;
#if defined(_WIN32) || defined(__CYGWIN__)
    VirtualFree(buffer, 0, MEM_RELEASE);
#else
    munmap(buffer, YENC_STAGING_SIZE);
#endif
}

struct Job {
    FileWriter *writer;
    char *buffer;
    Py_ssize_t length;
    long long offset;
};

// Never destroyed, as writer threads are still waiting on it at exit
struct Pool {
    std::mutex lock;
    std::condition_variable job_ready;
    std::condition_variable buffer_free;
    std::condition_variable job_done;
    std::deque<Job> jobs;
    std::vector<char *> free_buffers;
    // Buffers that exist, free or in use, more than pool_buffers only until a shrink is done
    Py_ssize_t allocated = 0;
    // Set by trim: buffers coming back are freed rather than kept, until the next acquire
    bool trimming = false;
    // Writers the pool held whose writes all landed, for writebehind_reap to release
    std::vector<FileWriter *> released;
};
Pool &pool = *new Pool();
std::mutex &pool_lock = pool.lock;
std::condition_variable &job_ready = pool.job_ready;
std::condition_variable &buffer_free = pool.buffer_free;
std::condition_variable &job_done = pool.job_done;
std::deque<Job> &jobs = pool.jobs;
std::vector<char *> &free_buffers = pool.free_buffers;
Py_ssize_t &allocated = pool.allocated;
bool &trimming = pool.trimming;
std::vector<FileWriter *> &released = pool.released;
std::atomic<bool> any_released{false};
std::atomic<bool> enabled{false};
bool started = false;
int pool_threads = 0;
int requested_threads = 0;
Py_ssize_t pool_buffers = 0;

// Guarded by pool_lock
uint64_t acquire_waits = 0;
uint64_t acquire_wait_nanos = 0;

/* Put a buffer back, or hand it back to be freed while trimming. Requires pool_lock. */
char *return_buffer_locked(char *buffer) {
    if (trimming || allocated > pool_buffers) {
        allocated--;
        return buffer;
    }
    free_buffers.push_back(buffer);
    return nullptr;
}

bool overlaps_queued(FileWriter *writer, long long begin, long long end) {
    for (const auto &range : writer->queued) {
        if (range.first < end && begin < range.second) return true;
    }
    return false;
}

void writer_thread() {
    for (;;) {
        Job job;
        {
            std::unique_lock<std::mutex> guard(pool_lock);
            job_ready.wait(guard, [] { return !jobs.empty(); });
            job = jobs.front();
            jobs.pop_front();
        }

        bool was_closed = false;
        unsigned long error_code = 0;
        filewriter_write_raw(job.writer, job.buffer, job.length, job.offset, &was_closed, &error_code);
        bool failed = was_closed || error_code;
        if (failed) {
            std::lock_guard<std::mutex> guard(job.writer->failed_lock);
            if (was_closed) {
                job.writer->async_closed.store(true, std::memory_order_relaxed);
            } else {
                unsigned long none = 0;
                job.writer->async_error.compare_exchange_strong(none, error_code, std::memory_order_relaxed);
            }
            job.writer->failed.emplace_back(job.offset, job.length);
        }

        char *discard;
        {
            std::lock_guard<std::mutex> guard(pool_lock);
            discard = return_buffer_locked(job.buffer);
            auto &queued = job.writer->queued;
            const std::pair<long long, long long> range(job.offset, job.offset + job.length);
            auto landed = std::find(queued.begin(), queued.end(), range);
            *landed = queued.back();
            queued.pop_back();
            if (failed) job.writer->failure_unreported = true;
            if (job.writer->pending.fetch_sub(1, std::memory_order_release) == 1 && job.writer->pool_held &&
                !job.writer->failure_unreported) {
                job.writer->pool_held = false;
                released.push_back(job.writer);
                any_released.store(true, std::memory_order_release);
            }
        }
        buffer_unmap(discard);
        buffer_free.notify_one();
        job_done.notify_all();
    }
}

} // namespace

bool writebehind_enabled() {
    return enabled.load(std::memory_order_relaxed);
}

Py_ssize_t writebehind_buffer_size() {
    return YENC_STAGING_SIZE;
}

char *writebehind_acquire(bool wait) {
    std::unique_lock<std::mutex> guard(pool_lock);
    if (free_buffers.empty() && allocated >= pool_buffers) {
        if (!wait) return nullptr;
        std::chrono::steady_clock::time_point started_at = std::chrono::steady_clock::now();
        buffer_free.wait(guard, [] { return !free_buffers.empty() || allocated < pool_buffers; });
        acquire_waits++;
        acquire_wait_nanos +=
            (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started_at)
                .count();
    }
    trimming = false;
    if (free_buffers.empty()) {
        allocated++;
        guard.unlock();
        char *buffer = buffer_map();
        if (!buffer) {
            guard.lock();
            allocated--;
            guard.unlock();
            buffer_free.notify_one();
        }
        return buffer;
    }
    char *buffer = free_buffers.back();
    free_buffers.pop_back();
    return buffer;
}

void writebehind_release(char *buffer) {
    char *discard;
    {
        std::lock_guard<std::mutex> guard(pool_lock);
        discard = return_buffer_locked(buffer);
    }
    buffer_unmap(discard);
    buffer_free.notify_one();
}

PyObject *writebehind_trim(PyObject *Py_UNUSED(module), PyObject *Py_UNUSED(ignored)) {
    std::vector<char *> discard;
    {
        std::lock_guard<std::mutex> guard(pool_lock);
        trimming = true;
        discard.swap(free_buffers);
        allocated -= (Py_ssize_t)discard.size();
    }
    for (char *buffer : discard) buffer_unmap(buffer);
    writebehind_reap();
    Py_RETURN_NONE;
}

void writebehind_submit(FileWriter *writer, char *buffer, Py_ssize_t length, long long offset) {
    writer->pending.fetch_add(1, std::memory_order_relaxed);
    const long long end = offset + length;
    {
        std::unique_lock<std::mutex> guard(pool_lock);
        job_done.wait(guard, [writer, offset, end] { return !overlaps_queued(writer, offset, end); });
        writer->queued.emplace_back(offset, end);
        jobs.push_back(Job{writer, buffer, length, offset});
    }
    job_ready.notify_one();
}

void writebehind_wait_overlapping(FileWriter *writer, long long begin, long long end) {
    if (writer->pending.load(std::memory_order_acquire) == 0) return;
    std::unique_lock<std::mutex> guard(pool_lock);
    job_done.wait(guard, [writer, begin, end] { return !overlaps_queued(writer, begin, end); });
}

void writebehind_drain(FileWriter *writer) {
    if (writer->pending.load(std::memory_order_acquire) == 0) return;
    std::unique_lock<std::mutex> guard(pool_lock);
    job_done.wait(guard, [writer] { return writer->pending.load(std::memory_order_acquire) == 0; });
}

bool writebehind_adopt(FileWriter *writer) {
    std::lock_guard<std::mutex> guard(pool_lock);
    if (writer->pool_held ||
        (writer->pending.load(std::memory_order_acquire) == 0 && !writer->failure_unreported)) {
        return false;
    }
    writer->pool_held = true;
    return true;
}

void writebehind_disown(FileWriter *writer) {
    bool release = false;
    {
        std::lock_guard<std::mutex> guard(pool_lock);
        if (writer->pending.load(std::memory_order_acquire) == 0) {
            writer->failure_unreported = false;
            release = writer->pool_held;
            writer->pool_held = false;
        }
    }
    if (release) Py_DECREF(writer);
}

void writebehind_reap() {
    if (!any_released.load(std::memory_order_acquire)) return;
    std::vector<FileWriter *> writers;
    {
        std::lock_guard<std::mutex> guard(pool_lock);
        writers.swap(released);
        any_released.store(false, std::memory_order_relaxed);
    }
    for (FileWriter *writer : writers) Py_DECREF(writer);
}

PyObject *writebehind_configure(PyObject *Py_UNUSED(module), PyObject *args, PyObject *kwargs) {
    static const char *keywords[] = {"threads", "memory", NULL};
    int threads = 0;
    Py_ssize_t memory = 0;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "i|n:set_write_behind", const_cast<char **>(keywords), &threads,
                                     &memory))
        return NULL;

    if (threads < 0 || memory < 0) {
        PyErr_SetString(PyExc_ValueError, "threads and memory must not be negative");
        return NULL;
    }

    if (threads == 0) {
        enabled.store(false, std::memory_order_relaxed);
        Py_RETURN_NONE;
    }

    if (memory == 0) {
        PyErr_SetString(PyExc_ValueError, "memory must be given when enabling write-behind");
        return NULL;
    }
    Py_ssize_t buffers = std::max<Py_ssize_t>(1, memory / writebehind_buffer_size());

    if (started) {
        if (threads != requested_threads) {
            PyErr_Format(PyExc_RuntimeError, "write-behind already started with %d threads", requested_threads);
            return NULL;
        }
        std::vector<char *> discard;
        {
            std::lock_guard<std::mutex> guard(pool_lock);
            pool_buffers = buffers;
            while (allocated > pool_buffers && !free_buffers.empty()) {
                discard.push_back(free_buffers.back());
                free_buffers.pop_back();
                allocated--;
            }
        }
        for (char *buffer : discard) buffer_unmap(buffer);
        buffer_free.notify_all();
        enabled.store(true, std::memory_order_relaxed);
        Py_RETURN_NONE;
    }

    {
        std::lock_guard<std::mutex> guard(pool_lock);
        pool_buffers = buffers;
    }
    int running = 0;
    try {
        for (; running < threads; running++) {
            std::thread(writer_thread).detach();
        }
    } catch (const std::exception &error) {
        if (running == 0) {
            PyErr_Format(PyExc_RuntimeError, "cannot start write-behind threads: %s", error.what());
            return NULL;
        }
    }
    started = true;
    requested_threads = threads;
    pool_threads = running;
    enabled.store(true, std::memory_order_relaxed);
    Py_RETURN_NONE;
}

PyObject *writebehind_stats(PyObject *Py_UNUSED(module), PyObject *args, PyObject *kwargs) {
    static const char *keywords[] = {"reset", NULL};
    int reset = 0;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "|p:write_behind_stats", const_cast<char **>(keywords), &reset))
        return NULL;

    Py_ssize_t buffers, allocated_count, free_count, queued;
    unsigned long long waits, wait_nanos;
    {
        std::lock_guard<std::mutex> guard(pool_lock);
        buffers = pool_buffers;
        allocated_count = allocated;
        free_count = (Py_ssize_t)free_buffers.size();
        queued = (Py_ssize_t)jobs.size();
        waits = acquire_waits;
        wait_nanos = acquire_wait_nanos;
        if (reset) {
            acquire_waits = 0;
            acquire_wait_nanos = 0;
        }
    }

    return Py_BuildValue("{s:O,s:i,s:n,s:n,s:n,s:n,s:K,s:K}", "enabled", enabled.load() ? Py_True : Py_False,
                         "threads", pool_threads, "buffers", buffers, "allocated", allocated_count, "free",
                         free_count, "queued", queued, "waits", waits, "wait_nanos", wait_nanos);
}
