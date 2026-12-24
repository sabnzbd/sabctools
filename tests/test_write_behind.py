import contextlib
import errno
import gc
import os
import signal
import sys
import threading
import time
import weakref

import pytest

import sabctools
from tests.test_decoder_sink import build_article, feed

# The pool is process-wide and its size is fixed once started
THREADS = 2
BUFFERS = 4
STAGING = 256 * 1024


@pytest.fixture(autouse=True)
def write_behind():
    sabctools.set_write_behind(THREADS, BUFFERS * STAGING)
    yield
    sabctools.set_write_behind(0)


@contextlib.contextmanager
def file_size_limit(limit):
    """Cap the size of files this process writes, with SIGXFSZ ignored so a write past it fails with EFBIG"""
    import resource

    previous_limit = resource.getrlimit(resource.RLIMIT_FSIZE)
    if previous_limit[1] != resource.RLIM_INFINITY and previous_limit[1] < limit:
        pytest.skip("the hard file size limit is below %d" % limit)
    previous_handler = signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
    try:
        resource.setrlimit(resource.RLIMIT_FSIZE, (limit, previous_limit[1]))
        yield
    finally:
        resource.setrlimit(resource.RLIMIT_FSIZE, previous_limit)
        signal.signal(signal.SIGXFSZ, previous_handler)


class TestConfiguration:
    def test_stats_report_the_pool(self):
        stats = sabctools.write_behind_stats()
        assert stats["enabled"] is True
        assert stats["threads"] == THREADS
        assert stats["buffers"] == BUFFERS

    def test_the_thread_count_cannot_change_once_started(self):
        with pytest.raises(RuntimeError):
            sabctools.set_write_behind(THREADS + 1, BUFFERS * STAGING)

    def test_the_buffer_count_can_change_once_started(self):
        sabctools.set_write_behind(THREADS, 2 * BUFFERS * STAGING)
        assert sabctools.write_behind_stats()["buffers"] == 2 * BUFFERS

    def test_memory_is_rounded_down_to_whole_buffers(self):
        sabctools.set_write_behind(THREADS, (BUFFERS + 1) * STAGING - 1)
        assert sabctools.write_behind_stats()["buffers"] == BUFFERS

    def test_enabling_needs_memory(self):
        with pytest.raises(ValueError):
            sabctools.set_write_behind(THREADS)

    def test_disabling_turns_it_off(self):
        sabctools.set_write_behind(0)
        assert sabctools.write_behind_stats()["enabled"] is False


class TestOutput:
    def test_body_spanning_more_buffers_than_the_pool(self, tmp_path):
        writer = sabctools.FileWriter(str(tmp_path / "big.bin"))
        payload = os.urandom((BUFFERS * 3) * STAGING + 12345)
        decoder = sabctools.Decoder(STAGING)
        decoder.expect("big", writer)
        response = feed(decoder, build_article(payload))[0]
        writer.flush()
        writer.close()

        assert response.bytes_decoded == len(payload)
        assert response.crc is not None
        assert open(writer.path, "rb").read() == payload

    def test_many_connections_share_the_pool(self, tmp_path):
        writer = sabctools.FileWriter(str(tmp_path / "shared.bin"))
        parts = [os.urandom(700_000) for _ in range(24)]
        size = sum(len(part) for part in parts)
        decoders = [sabctools.Decoder(STAGING) for _ in range(8)]

        def connection(index):
            decoder = decoders[index]
            for part in range(index, len(parts), len(decoders)):
                decoder.expect(part, writer)
                begin = part * 700_000
                feed(decoder, build_article(parts[part], begin=begin, total=size, part=part + 1))

        threads = [threading.Thread(target=connection, args=(index,)) for index in range(len(decoders))]
        for thread in threads:
            thread.start()
        for thread in threads:
            thread.join()
        writer.close()

        assert open(writer.path, "rb").read() == b"".join(parts)

    def test_buffers_return_to_the_pool(self, tmp_path):
        writer = sabctools.FileWriter(str(tmp_path / "returned.bin"))
        decoder = sabctools.Decoder(STAGING)
        for index in range(10):
            decoder.expect(index, writer)
            feed(decoder, build_article(os.urandom(300_000), begin=index * 300_000, total=3_000_000))
        writer.flush()

        stats = sabctools.write_behind_stats()
        assert 0 < stats["allocated"] <= BUFFERS
        assert stats["free"] == stats["allocated"]
        writer.close()

    def test_a_dropped_writer_still_lands_its_writes(self, tmp_path):
        path = str(tmp_path / "dropped.bin")
        payload = os.urandom(2 * STAGING)
        writer = sabctools.FileWriter(path)
        reference = weakref.ref(writer)
        decoder = sabctools.Decoder(STAGING)
        decoder.expect("dropped", writer)
        response = feed(decoder, build_article(payload))[0]
        del writer, response
        decoder.clear_expected()
        gc.collect()

        deadline = time.monotonic() + 10
        while reference() is not None and time.monotonic() < deadline:
            sabctools.write_behind_trim()
            time.sleep(0.01)
        assert reference() is None
        assert open(path, "rb").read() == payload

    def test_disabled_writes_inline(self, tmp_path):
        sabctools.set_write_behind(0)
        writer = sabctools.FileWriter(str(tmp_path / "inline.bin"))
        payload = os.urandom(100_000)
        decoder = sabctools.Decoder(STAGING)
        decoder.expect("inline", writer)
        feed(decoder, build_article(payload))

        # No flush or close: an inline write has completed when the response has
        assert open(writer.path, "rb").read() == payload
        writer.close()

    def test_more_connections_than_buffers_on_one_thread(self, tmp_path):
        writer = sabctools.FileWriter(str(tmp_path / "crowded.bin"))
        connections = BUFFERS + 2
        payloads = [os.urandom(700_000) for _ in range(connections)]
        size = 700_000 * connections
        wires = []
        decoders = []
        for index, payload in enumerate(payloads):
            decoder = sabctools.Decoder(STAGING)
            decoder.expect(index, writer)
            decoders.append(decoder)
            wires.append(build_article(payload, begin=index * 700_000, total=size, part=index + 1))

        def round_robin():
            positions = [0] * connections
            while any(position < len(wire) for position, wire in zip(positions, wires)):
                for index, decoder in enumerate(decoders):
                    wire = wires[index]
                    if positions[index] >= len(wire):
                        continue
                    buffer = memoryview(decoder)
                    count = min(len(buffer), len(wire) - positions[index], 64 * 1024)
                    buffer[:count] = wire[positions[index] : positions[index] + count]
                    buffer.release()
                    decoder.process(count)
                    positions[index] += count
                    list(decoder)

        thread = threading.Thread(target=round_robin, daemon=True)
        thread.start()
        thread.join(timeout=20)
        assert not thread.is_alive(), "decoders holding every buffer between reads starved the rest"
        writer.close()

        assert open(writer.path, "rb").read() == b"".join(payloads)


class TestTrim:
    def write(self, writer, count=10, size=300_000):
        decoder = sabctools.Decoder(STAGING)
        payloads = [os.urandom(size) for _ in range(count)]
        for index, payload in enumerate(payloads):
            decoder.expect(index, writer)
            feed(decoder, build_article(payload, begin=index * size, total=count * size, part=index + 1))
        return b"".join(payloads)

    def test_idle_buffers_are_freed(self, tmp_path):
        writer = sabctools.FileWriter(str(tmp_path / "idle.bin"))
        self.write(writer)
        writer.flush()
        sabctools.write_behind_trim()

        stats = sabctools.write_behind_stats()
        assert stats["allocated"] == 0
        assert stats["free"] == 0
        writer.close()

    def test_buffers_still_being_written_are_freed_when_done(self, tmp_path):
        writer = sabctools.FileWriter(str(tmp_path / "in_flight.bin"))
        expected = self.write(writer, count=20)
        sabctools.write_behind_trim()
        writer.flush()

        assert sabctools.write_behind_stats()["allocated"] == 0
        writer.close()
        assert open(writer.path, "rb").read() == expected

    def test_decoding_after_a_trim_allocates_again(self, tmp_path):
        sabctools.write_behind_trim()
        writer = sabctools.FileWriter(str(tmp_path / "again.bin"))
        expected = self.write(writer)
        writer.flush()

        stats = sabctools.write_behind_stats()
        assert stats["allocated"] > 0
        assert stats["free"] == stats["allocated"]
        writer.close()
        assert open(writer.path, "rb").read() == expected

    def test_trims_do_not_strand_waiting_decoders(self, tmp_path):
        writer = sabctools.FileWriter(str(tmp_path / "waiting.bin"))
        wire = build_article(os.urandom(BUFFERS * 4 * STAGING))

        def decode():
            decoder = sabctools.Decoder(STAGING)
            for _ in range(3):
                decoder.expect("waiting", writer)
                feed(decoder, wire)

        threads = [threading.Thread(target=decode, daemon=True) for _ in range(BUFFERS)]
        for thread in threads:
            thread.start()
        deadline = time.monotonic() + 10
        while any(thread.is_alive() for thread in threads) and time.monotonic() < deadline:
            sabctools.write_behind_trim()
        assert not any(thread.is_alive() for thread in threads), "a trim stranded a waiting decoder"
        writer.close()


class TestResize:
    write = TestTrim.write

    def test_shrinking_frees_idle_buffers_beyond_the_new_size(self, tmp_path):
        writers = [sabctools.FileWriter(str(tmp_path / f"idle{index}.bin")) for index in range(BUFFERS)]
        deadline = time.monotonic() + 10
        while sabctools.write_behind_stats()["allocated"] < 2 and time.monotonic() < deadline:
            threads = [threading.Thread(target=self.write, args=(writer,)) for writer in writers]
            for thread in threads:
                thread.start()
            for thread in threads:
                thread.join()
        for writer in writers:
            writer.flush()
        assert sabctools.write_behind_stats()["allocated"] >= 2

        sabctools.set_write_behind(THREADS, STAGING)

        stats = sabctools.write_behind_stats()
        assert stats["buffers"] == 1
        assert stats["allocated"] == stats["free"] == 1
        for writer in writers:
            writer.close()

    def test_buffers_in_use_beyond_a_smaller_size_are_freed_when_done(self, tmp_path):
        writer = sabctools.FileWriter(str(tmp_path / "in_flight.bin"))
        expected = self.write(writer, count=20)
        sabctools.set_write_behind(THREADS, STAGING)
        writer.flush()

        assert sabctools.write_behind_stats()["allocated"] <= 1
        writer.close()
        assert open(writer.path, "rb").read() == expected

    def test_resizing_does_not_strand_waiting_decoders(self, tmp_path):
        writer = sabctools.FileWriter(str(tmp_path / "waiting.bin"))
        wire = build_article(os.urandom(BUFFERS * 4 * STAGING))

        def decode():
            decoder = sabctools.Decoder(STAGING)
            for _ in range(3):
                decoder.expect("waiting", writer)
                feed(decoder, wire)

        threads = [threading.Thread(target=decode, daemon=True) for _ in range(BUFFERS)]
        for thread in threads:
            thread.start()
        deadline = time.monotonic() + 10
        sizes = [STAGING, 2 * BUFFERS * STAGING, BUFFERS * STAGING]
        while any(thread.is_alive() for thread in threads) and time.monotonic() < deadline:
            sabctools.set_write_behind(THREADS, sizes[0])
            sizes.append(sizes.pop(0))
        assert not any(thread.is_alive() for thread in threads), "a resize stranded a waiting decoder"
        writer.close()


class TestErrors:
    def test_a_closed_sink_is_reported_on_the_response(self, tmp_path):
        writer = sabctools.FileWriter(str(tmp_path / "closed.bin"))
        writer.close()
        decoder = sabctools.Decoder(STAGING)
        decoder.expect("doomed", writer)
        decoder.expect("fine", None)
        payload = os.urandom(1000)
        responses = feed(decoder, build_article(payload) + build_article(payload))

        assert responses[0].sink_failed
        assert isinstance(responses[0].sink_error, ValueError)
        assert not responses[1].sink_failed
        assert bytes(responses[1].data) == payload

    def test_flush_raises_nothing_after_success(self, tmp_path):
        writer = sabctools.FileWriter(str(tmp_path / "ok.bin"))
        decoder = sabctools.Decoder(STAGING)
        decoder.expect("ok", writer)
        feed(decoder, build_article(os.urandom(1000)))
        writer.flush()
        writer.close()

    def test_no_failed_ranges_after_success(self, tmp_path):
        writer = sabctools.FileWriter(str(tmp_path / "ok.bin"))
        decoder = sabctools.Decoder(STAGING)
        decoder.expect("ok", writer)
        feed(decoder, build_article(os.urandom(1000)))
        assert writer.failed_ranges() == []
        writer.close()

    @pytest.mark.skipif(sys.platform == "win32", reason="needs RLIMIT_FSIZE")
    def test_failed_ranges_cover_what_did_not_land(self, tmp_path):
        limit = 1_000_000
        size = 600_000
        count = 4
        writer = sabctools.FileWriter(str(tmp_path / "limited.bin"))
        decoder = sabctools.Decoder(STAGING)
        wire = b""
        for index in range(count):
            decoder.expect(index, writer)
            wire += build_article(os.urandom(size), begin=index * size, total=count * size, part=index + 1)

        with file_size_limit(limit):
            responses = feed(decoder, wire)
            with pytest.raises(OSError) as error:
                writer.flush()
            ranges = writer.failed_ranges()

        assert error.value.errno == errno.EFBIG
        assert ranges
        assert ranges[0][0] < limit
        # Every article past the limit either failed on its response or lies in a failed range
        for index, response in enumerate(responses):
            begin = index * size
            if begin + size <= limit or response.sink_failed:
                continue
            assert any(start <= max(begin, limit) and begin + size <= start + length for start, length in ranges)
        writer.close()

    def test_nothing_to_take_after_success(self, tmp_path):
        writer = sabctools.FileWriter(str(tmp_path / "ok.bin"))
        decoder = sabctools.Decoder(STAGING)
        decoder.expect("ok", writer)
        feed(decoder, build_article(os.urandom(1000)))
        assert writer.take_failed() == []
        writer.close()

    def test_a_write_can_follow_a_taken_failure(self, tmp_path):
        """The file is deleted while closed for being idle, so queued writes fail until it is back"""
        path = tmp_path / "failing.bin"
        writer = sabctools.FileWriter(path)
        sabctools.set_max_open_files(1)
        try:
            other = sabctools.FileWriter(tmp_path / "other.bin")
        finally:
            sabctools.set_max_open_files(32)
        path.unlink()

        payload = os.urandom(1000)

        def stream():
            decoder = sabctools.Decoder(STAGING)
            decoder.expect("article", writer)
            return feed(decoder, build_article(payload, begin=500, total=1500))[0]

        assert not stream().sink_failed, "queued, so it fails after its response"
        with pytest.raises(FileNotFoundError):
            writer.flush()
        assert stream().sink_failed, "refused until the failure is taken"
        assert not path.exists()

        assert writer.failed_ranges() == [(500, 1000)]
        assert writer.take_failed() == [(500, 1000)]
        assert writer.take_failed() == writer.failed_ranges() == []
        writer.flush()

        path.touch()
        assert not stream().sink_failed
        writer.flush()
        assert path.read_bytes() == bytes(500) + payload
        writer.close()
        other.close()

    def test_a_failure_can_be_taken_after_close(self, tmp_path):
        """Queued while close() waits for another write, a write may find the file closed"""
        writer = sabctools.FileWriter(tmp_path / "closing.bin")
        data = bytes(64 * 1024 * 1024)
        writing = threading.Thread(target=writer.write, args=(data, 0), daemon=True)
        writing.start()
        while writing.is_alive() and not writer.size:
            pass
        closing = threading.Thread(target=writer.close, daemon=True)
        closing.start()
        time.sleep(0.005)
        decoder = sabctools.Decoder(STAGING)
        decoder.expect("article", writer)
        feed(decoder, build_article(os.urandom(1000), begin=len(data), total=len(data) + 1000))
        writing.join(60)
        closing.join(60)
        writer.take_failed()
        writer.flush()
        assert writer.failed_ranges() == []

    def test_streaming_to_more_files_than_may_be_open(self, tmp_path):
        sabctools.set_max_open_files(2)
        try:
            writers = [sabctools.FileWriter(tmp_path / f"{index}.bin") for index in range(8)]
            payloads = [os.urandom(3 * STAGING) for _ in writers]
            decoders = [sabctools.Decoder(STAGING) for _ in writers]
            size = STAGING
            for part in range(3):
                for writer, payload, decoder in zip(writers, payloads, decoders):
                    begin = part * size
                    decoder.expect(part, writer)
                    article = build_article(
                        payload[begin : begin + size], begin=begin, total=len(payload), part=part + 1
                    )
                    assert not feed(decoder, article)[0].sink_failed
            for writer, payload in zip(writers, payloads):
                writer.close()
                assert writer.take_failed() == []
                assert open(writer.path, "rb").read() == payload
        finally:
            sabctools.set_max_open_files(32)


class TestLifetime:
    def test_a_dropped_writer_is_released_once_its_writes_land(self, tmp_path):
        writer = sabctools.FileWriter(str(tmp_path / "released.bin"))
        reference = weakref.ref(writer)
        decoder = sabctools.Decoder(STAGING)
        decoder.expect("released", writer)
        response = feed(decoder, build_article(os.urandom(4 * STAGING)))[0]
        del writer, response
        gc.collect()

        deadline = time.monotonic() + 10
        while reference() is not None and time.monotonic() < deadline:
            sabctools.write_behind_trim()
            time.sleep(0.01)
        assert reference() is None

    @pytest.mark.skipif(sys.platform == "win32", reason="needs RLIMIT_FSIZE")
    def test_a_dropped_writer_keeps_its_failure_until_flushed(self, tmp_path):
        limit = 100_000
        writer = sabctools.FileWriter(str(tmp_path / "failed.bin"))
        reference = weakref.ref(writer)
        decoder = sabctools.Decoder(STAGING)
        decoder.expect("failed", writer)

        with file_size_limit(limit):
            response = feed(decoder, build_article(os.urandom(4 * STAGING)))[0]
            del writer, response
            gc.collect()
            for _ in range(50):
                sabctools.write_behind_trim()
                time.sleep(0.01)
            writer = reference()
            assert writer is not None
            with pytest.raises(OSError) as error:
                writer.flush()
            assert writer.failed_ranges()

        assert error.value.errno == errno.EFBIG
        del writer
        gc.collect()
        assert reference() is None


class TestOrdering:
    # Two writer threads race to land jobs in any order, so each case is repeated
    ROUNDS = 50

    def queue(self, writer, payload, begin=0, total=None):
        decoder = sabctools.Decoder(STAGING)
        decoder.expect("queued", writer)
        feed(decoder, build_article(payload, begin=begin, total=total))

    def test_a_later_overlapping_stream_lands_over_an_earlier_one(self, tmp_path):
        for round in range(self.ROUNDS):
            writer = sabctools.FileWriter(str(tmp_path / ("refetched%d.bin" % round)))
            first, second = os.urandom(STAGING), os.urandom(1000)
            wires = [build_article(first), build_article(second, total=STAGING)]
            decoders = [sabctools.Decoder(STAGING), sabctools.Decoder(STAGING)]
            for decoder in decoders:
                decoder.expect("queued", writer)
            # Queued microseconds apart, so the short second job can finish first
            for decoder, wire in zip(decoders, wires):
                feed(decoder, wire)
            writer.close()

            assert open(writer.path, "rb").read() == second + first[1000:]

    def test_a_direct_write_lands_over_a_queued_one(self, tmp_path):
        for round in range(self.ROUNDS):
            writer = sabctools.FileWriter(str(tmp_path / ("direct%d.bin" % round)))
            queued, direct = os.urandom(2 * STAGING), os.urandom(2 * STAGING)
            self.queue(writer, queued)
            writer.write(direct, 0)
            writer.close()

            assert open(writer.path, "rb").read() == direct

    def test_preallocate_lands_after_queued_writes(self, tmp_path):
        for round in range(self.ROUNDS):
            writer = sabctools.FileWriter(str(tmp_path / ("sized%d.bin" % round)))
            payload = os.urandom(2 * STAGING)
            self.queue(writer, payload)
            writer.preallocate(100)
            writer.close()

            assert open(writer.path, "rb").read() == payload[:100]

    def test_writes_to_other_ranges_do_not_wait(self, tmp_path):
        writer = sabctools.FileWriter(str(tmp_path / "apart.bin"))
        payloads = [os.urandom(STAGING) for _ in range(4)]
        for index, payload in enumerate(payloads[:2]):
            self.queue(writer, payload, begin=index * STAGING, total=4 * STAGING)
        writer.write(b"".join(payloads[2:]), 2 * STAGING)
        writer.close()

        assert open(writer.path, "rb").read() == b"".join(payloads)
