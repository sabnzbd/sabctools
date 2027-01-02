import gc
import glob
import hashlib
import os
import sys
import zlib
from typing import Optional

import pytest

import sabctools
from tests.testsupport import read_plain_yenc_file, read_uu_file


def build_article(
    payload: bytes,
    begin: int = 0,
    total: Optional[int] = None,
    name: str = "test.bin",
    part: int = 1,
    crc: Optional[int] = None,
) -> bytes:
    """One yEnc part as it arrives on the wire, so a body of any size can be built"""
    total = len(payload) if total is None else total
    encoded, real_crc = sabctools.yenc_encode(payload)
    crc = real_crc if crc is None else crc
    header = (
        f"222 0 <{name}-{part}>\r\n"
        f"=ybegin part={part} line=128 size={total} name={name}\r\n"
        f"=ypart begin={begin + 1} end={begin + len(payload)}\r\n"
    ).encode()
    trailer = f"\r\n=yend size={len(payload)} part={part} pcrc32={crc:08x}\r\n.\r\n".encode()
    return header + encoded + trailer


def feed(decoder, wire: bytes, chunk: int = 0):
    """Push bytes through the decoder's buffer, returning the responses produced"""
    responses = []
    view_of = memoryview(wire)
    position = 0
    while position < len(view_of):
        buffer = memoryview(decoder)
        count = min(len(buffer), len(view_of) - position)
        if chunk:
            count = min(count, chunk)
        buffer[:count] = view_of[position : position + count]
        buffer.release()
        decoder.process(count)
        position += count
        responses.extend(decoder)
    return responses


@pytest.fixture
def writer(tmp_path):
    target = sabctools.FileWriter(str(tmp_path / "target.bin"))
    yield target
    target.close()


class TestPairing:
    """The request queue lives in the decoder so a response cannot be matched with the
    wrong request. Kept in Python alongside this one, the two could drift, and a drift
    writes one article's bytes into another article's file at a plausible offset."""

    def test_context_comes_back_on_the_response(self):
        data = read_plain_yenc_file("test_regular.yenc")
        decoder = sabctools.Decoder(len(data) * 2)
        decoder.expect("first")
        decoder.expect("second")
        assert decoder.expected == 2

        responses = feed(decoder, bytes(data) * 2)
        assert [response.context for response in responses] == ["first", "second"]
        assert decoder.expected == 0

    def test_without_expect_the_context_is_none(self):
        """Existing callers that never pair keep working exactly as before"""
        data = read_plain_yenc_file("test_regular.yenc")
        decoder = sabctools.Decoder(len(data))
        response = feed(decoder, bytes(data))[0]
        assert response.context is None
        assert response.data is not None
        assert response.bytes_decoded == 384000

    def test_expect_while_an_unrequested_response_arrives(self, writer):
        """The arriving response keeps no context and no sink, the next one gets both"""
        unrequested = build_article(b"u" * 1000)
        decoder = sabctools.Decoder(1 << 20)
        assert feed(decoder, unrequested[:500]) == []
        decoder.expect("article", writer)
        assert decoder.expected == 2
        assert decoder.pending == (None, "article")

        responses = feed(decoder, unrequested[500:] + build_article(b"r" * 2000))
        assert [response.context for response in responses] == [None, "article"]
        assert responses[0].data == b"u" * 1000
        assert responses[1].data is None
        assert open(writer.path, "rb").read() == b"r" * 2000

    def test_sink_must_be_a_filewriter(self):
        """Duck typing is not enough: the write happens from C with the GIL released"""
        decoder = sabctools.Decoder(4096)
        with pytest.raises(TypeError):
            decoder.expect("ctx", object())
        with pytest.raises(TypeError):
            decoder.expect("ctx", "not a writer")

    def test_none_sink_is_accepted(self):
        decoder = sabctools.Decoder(4096)
        decoder.expect("ctx", None)
        assert decoder.expected == 1


class TestSinkOutput:
    def test_matches_the_bytearray_path_exactly(self, writer):
        """The sink is only worth having if it produces the same bytes"""
        data = bytes(read_plain_yenc_file("test_regular.yenc"))

        reference = feed(sabctools.Decoder(len(data)), data)[0]

        decoder = sabctools.Decoder(len(data))
        decoder.expect("article", writer)
        streamed = feed(decoder, data)[0]
        writer.close()

        assert streamed.data is None, "a streamed response must not also build a bytearray"
        assert streamed.bytes_decoded == reference.bytes_decoded
        assert streamed.crc == reference.crc
        assert streamed.part_begin == reference.part_begin

        on_disk = open(writer.path, "rb").read()
        assert on_disk[streamed.part_begin :] == bytes(reference.data)

    def test_lands_at_the_offset_from_the_headers(self, writer):
        payload = b"payload at an offset"
        decoder = sabctools.Decoder(65536)
        decoder.expect("article", writer)
        response = feed(decoder, build_article(payload, begin=4096, total=8192))[0]
        writer.close()

        assert response.part_begin == 4096
        contents = open(writer.path, "rb").read()
        assert contents[4096 : 4096 + len(payload)] == payload
        assert contents[:4096] == b"\0" * 4096

    def test_parts_arriving_out_of_order(self, writer):
        """Articles do not arrive in order, which is the whole reason for writing at an
        offset rather than appending"""
        parts = [os.urandom(1000) for _ in range(4)]
        total = sum(len(part) for part in parts)

        decoder = sabctools.Decoder(65536)
        for index in (2, 0, 3, 1):
            decoder.expect(index, writer)
            feed(decoder, build_article(parts[index], begin=index * 1000, total=total, part=index + 1))
        writer.close()

        assert open(writer.path, "rb").read() == b"".join(parts)

    def test_body_larger_than_the_staging_buffer(self, writer):
        """Anything over YENC_STAGING_SIZE is written in pieces, and the pieces have to
        land contiguously and still checksum"""
        payload = os.urandom(3 * 1024 * 1024)
        decoder = sabctools.Decoder(256 * 1024)
        decoder.expect("big", writer)
        response = feed(decoder, build_article(payload))[0]
        writer.close()

        assert response.bytes_decoded == len(payload)
        assert response.crc is not None, "the CRC has to survive being folded across flushes"
        assert open(writer.path, "rb").read() == payload

    def test_response_split_across_many_reads(self, writer):
        """A response normally spans several socket reads, so the staging buffer has to
        carry over between process() calls"""
        payload = os.urandom(400_000)
        decoder = sabctools.Decoder(64 * 1024)
        decoder.expect("split", writer)
        response = feed(decoder, build_article(payload), chunk=1024)[0]
        writer.close()

        assert response.bytes_decoded == len(payload)
        assert open(writer.path, "rb").read() == payload

    def test_the_staging_buffer_is_reused(self, writer):
        """Streaming exists to remove the per-article allocation, so many articles must
        not grow the decoder's memory"""
        decoder = sabctools.Decoder(256 * 1024)
        payload = os.urandom(200_000)
        for index in range(20):
            decoder.expect(index, writer)
            feed(decoder, build_article(payload, begin=index * len(payload), total=20 * len(payload)))
        writer.close()

        assert os.path.getsize(writer.path) == 20 * len(payload)


class TestSinkBounds:
    def test_a_range_beyond_the_limit_is_discarded(self, tmp_path):
        """An =ypart range past the limit would extend the file, so nothing is written"""
        target = sabctools.FileWriter(str(tmp_path / "target.bin"))
        decoder = sabctools.Decoder(1 << 20)
        decoder.expect("far", target, block_size=64, max_end=1000)
        response = feed(decoder, build_article(b"x" * 8, begin=68719476736, total=1000))[0]
        target.close()

        assert response.crc is None
        assert response.block_crcs is None
        assert response.sink_failed is False
        assert os.path.getsize(target.path) == 0

    def test_a_range_within_the_limit_is_written(self, tmp_path):
        target = sabctools.FileWriter(str(tmp_path / "target.bin"))
        decoder = sabctools.Decoder(1 << 20)
        decoder.expect("ok", target, max_end=1000)
        response = feed(decoder, build_article(b"x" * 100, begin=900, total=1000))[0]
        target.close()

        assert response.crc is not None
        assert open(target.path, "rb").read()[900:] == b"x" * 100

    @pytest.mark.parametrize("argument", ["block_size", "max_end", "part", "size"])
    def test_negative_sizes_are_rejected(self, argument):
        with pytest.raises(ValueError):
            sabctools.Decoder(4096).expect("ctx", None, **{argument: -1})

    @pytest.mark.parametrize("argument", ["block_size", "max_end", "part", "size"])
    def test_sizes_must_be_an_int_or_none(self, argument):
        with pytest.raises(TypeError):
            sabctools.Decoder(4096).expect("ctx", None, **{argument: "1000"})

    def test_a_block_size_of_none_reports_no_block_crcs(self):
        decoder = sabctools.Decoder(1 << 20)
        decoder.expect("ctx", None, block_size=None)
        response = feed(decoder, build_article(b"x" * 100))[0]
        assert response.crc is not None
        assert response.block_crcs is None

    def test_block_size_and_max_end_are_keyword_only(self):
        with pytest.raises(TypeError):
            sabctools.Decoder(4096).expect("ctx", None, 64)

    @pytest.mark.parametrize("streamed", [True, False])
    def test_a_body_past_its_range_reports_only_its_range(self, tmp_path, streamed):
        """The whole body is checked against =yend and reported in crc, while only the range is kept"""
        encoded, crc = sabctools.yenc_encode(b"L" * 150)
        wire = (
            b"222 0 <test.bin-1>\r\n"
            b"=ybegin part=1 line=128 size=200 name=test.bin\r\n"
            b"=ypart begin=1 end=100\r\n" + encoded + f"\r\n=yend size=150 part=1 pcrc32={crc:08x}\r\n.\r\n".encode()
        )
        target = sabctools.FileWriter(str(tmp_path / "target.bin")) if streamed else None
        decoder = sabctools.Decoder(1 << 20)
        decoder.expect("long", target, block_size=64)
        response = feed(decoder, wire)[0]
        if target:
            target.close()

        assert response.bytes_decoded == 100
        assert response.crc == response.crc_expected == crc
        assert response.block_crcs == [zlib.crc32(b"L" * 64), zlib.crc32(b"L" * 36)]
        if streamed:
            assert open(target.path, "rb").read() == b"L" * 100
        else:
            assert response.data == b"L" * 100

    def test_a_body_with_a_wrong_crc_is_still_rejected(self):
        """Keeping only the range must not hide damage in the bytes that are dropped"""
        encoded, _ = sabctools.yenc_encode(b"L" * 150)
        wire = (
            b"222 0 <test.bin-1>\r\n"
            b"=ybegin part=1 line=128 size=200 name=test.bin\r\n"
            b"=ypart begin=1 end=100\r\n"
            + encoded
            + f"\r\n=yend size=150 part=1 pcrc32={zlib.crc32(b'L' * 100):08x}\r\n.\r\n".encode()
        )
        decoder = sabctools.Decoder(1 << 20)
        decoder.expect("long")
        assert feed(decoder, wire)[0].crc is None

    @pytest.mark.parametrize("streamed", [True, False])
    def test_a_range_past_max_end_is_discarded_on_both_paths(self, tmp_path, streamed):
        target = sabctools.FileWriter(str(tmp_path / "target.bin")) if streamed else None
        decoder = sabctools.Decoder(1 << 20)
        decoder.expect("far", target, block_size=64, max_end=150)
        response = feed(decoder, build_article(b"x" * 100, begin=100, total=200))[0]
        if target:
            target.close()

        assert response.bytes_decoded == 0
        assert response.data is None
        assert response.crc is None
        assert response.block_crcs is None

    @pytest.mark.parametrize(
        "size, max_end, written", [(150, None, 150), (150, 0, 150), (100, None, 100), (0, 100, 100), (100, 50, 0)]
    )
    @pytest.mark.parametrize("streamed", [True, False])
    def test_a_single_part_body_stops_at_its_end(self, tmp_path, size, max_end, written, streamed):
        """Without =ypart the end comes from the =ybegin size, or max_end when that is missing.
        The block CRCs describe exactly the bytes kept, on both paths."""
        encoded, crc = sabctools.yenc_encode(b"L" * 150)
        wire = (
            b"222 0 <test.bin>\r\n"
            + f"=ybegin line=128 size={size} name=test.bin\r\n".encode()
            + encoded
            + f"\r\n=yend size=150 crc32={crc:08x}\r\n.\r\n".encode()
        )
        target = sabctools.FileWriter(str(tmp_path / "target.bin")) if streamed else None
        decoder = sabctools.Decoder(1 << 20)
        # Two pieces, few enough to be kept without a size in the header
        decoder.expect("single", target, block_size=128, max_end=max_end)
        response = feed(decoder, wire)[0]
        if target:
            target.close()

        kept = b"L" * written
        if streamed:
            assert open(target.path, "rb").read() == kept
        else:
            assert (response.data or b"") == kept
        assert response.bytes_decoded == written
        if written:
            assert response.crc == response.crc_expected == crc
            assert response.block_crcs == [zlib.crc32(kept[:128]), zlib.crc32(kept[128:])][: 1 + (written > 128)]
        else:
            assert response.crc is None
            assert response.block_crcs is None

    @pytest.mark.parametrize("chunk", [0, 7])
    def test_a_body_longer_than_its_range_does_not_touch_the_next_article(self, tmp_path, chunk):
        """The header says 100 bytes, the body carries 150: the extra must not land on the neighbour"""
        neighbour = b"N" * 100
        long_body = b"L" * 150
        encoded, crc = sabctools.yenc_encode(long_body)
        wire = (
            b"222 0 <test.bin-1>\r\n"
            b"=ybegin part=1 line=128 size=200 name=test.bin\r\n"
            b"=ypart begin=1 end=100\r\n" + encoded + f"\r\n=yend size=150 part=1 pcrc32={crc:08x}\r\n.\r\n".encode()
        )
        target = sabctools.FileWriter(str(tmp_path / "target.bin"))
        decoder = sabctools.Decoder(1 << 20)
        decoder.expect("neighbour", target)
        decoder.expect("long", target)
        responses = feed(decoder, build_article(neighbour, begin=100, total=200, part=2) + wire, chunk=chunk)
        target.close()

        assert responses[1].bytes_decoded == 100
        assert responses[1].part_size == 100
        contents = open(target.path, "rb").read()
        assert contents[:100] == b"L" * 100
        assert contents[100:200] == neighbour

    @pytest.mark.parametrize("chunk", [0, 7])
    @pytest.mark.parametrize(
        "second_header",
        [
            b"=ypart begin=101 end=200\r\n",
            b"=ypart begin=0 end=0\r\n",
            b"=ybegin line=128 size=1000 name=test.bin\r\n",
        ],
    )
    def test_a_second_body_in_one_response_is_discarded(self, tmp_path, chunk, second_header):
        """Headers after the first =yend would move the range the limit was checked against"""
        first = build_article(b"x" * 100, total=1000)
        encoded, crc = sabctools.yenc_encode(b"Z" * 100)
        wire = (
            first[: -len(b".\r\n")]
            + second_header
            + encoded
            + f"\r\n=yend size=100 part=1 pcrc32={crc:08x}\r\n.\r\n".encode()
        )
        target = sabctools.FileWriter(str(tmp_path / "target.bin"))
        decoder = sabctools.Decoder(1 << 20)
        decoder.expect("two bodies", target, max_end=100)
        response = feed(decoder, wire, chunk=chunk)[0]
        target.close()

        assert response.crc is None
        assert open(target.path, "rb").read() == b"x" * 100


class TestSinkErrors:
    def test_a_closed_sink_fails_the_article_not_the_connection(self, tmp_path):
        """A job deleted mid-download closes the file under an article still arriving.

        Raising here would abandon the decoder inside a response, leaving the rest of
        that article in the buffer to be parsed as the next one - so one closed file
        would cost the whole connection. The response is consumed to its end instead
        and the failure reported on the response.
        """
        target = sabctools.FileWriter(str(tmp_path / "closed.bin"))
        target.close()

        decoder = sabctools.Decoder(65536)
        decoder.expect("article", target)
        responses = feed(decoder, build_article(b"x" * 5000))

        assert len(responses) == 1
        assert responses[0].sink_failed is True
        assert responses[0].data is None, "nothing was kept, so there is nothing to save"
        assert responses[0].context == "article"

    def test_the_stream_stays_in_sync_after_a_sink_failure(self, tmp_path):
        """The point of not raising: the next article on the same connection still
        decodes. This is what a mid-response abort would destroy."""
        closed = sabctools.FileWriter(str(tmp_path / "closed.bin"))
        closed.close()
        good = sabctools.FileWriter(str(tmp_path / "good.bin"))

        decoder = sabctools.Decoder(1 << 20)
        decoder.expect("doomed", closed)
        decoder.expect("fine", good)

        payload = b"y" * 4000
        wire = build_article(b"x" * 5000, name="a.bin") + build_article(payload, name="b.bin")
        responses = feed(decoder, wire)

        assert [r.context for r in responses] == ["doomed", "fine"]
        assert responses[0].sink_failed is True
        assert responses[1].sink_failed is False, "the second article was collateral damage"
        assert responses[1].bytes_decoded == len(payload)
        good.close()
        assert open(str(tmp_path / "good.bin"), "rb").read() == payload

    def test_a_sink_closed_partway_through_is_reported(self, tmp_path):
        """The realistic shape: the file is open when the article starts and closed
        while its body is still arriving"""
        target = sabctools.FileWriter(str(tmp_path / "midway.bin"))
        decoder = sabctools.Decoder(64 * 1024)
        decoder.expect("article", target)

        # Larger than the staging buffer, so flushes happen while the body arrives
        wire = memoryview(build_article(b"z" * (2 * 1024 * 1024)))
        responses = []
        position = 0
        closed = False
        while position < len(wire):
            buffer = memoryview(decoder)
            count = min(len(buffer), len(wire) - position)
            buffer[:count] = wire[position : position + count]
            buffer.release()
            decoder.process(count)
            responses.extend(decoder)
            position += count
            if not closed and position > len(wire) // 2:
                target.close()  # the job is deleted right here
                closed = True

        assert closed, "the sink was never closed, so nothing was tested"
        assert len(responses) == 1, "the response still has to complete"
        assert responses[0].sink_failed is True
        assert responses[0].data is None

    def test_a_bad_crc_is_still_reported(self, writer):
        """The bytes are already on disk by the time the CRC is known, which matches
        what the cache path does: the data is kept so par2 can repair it"""
        payload = b"z" * 5000
        wire = build_article(payload, crc=0xDEADBEEF)
        decoder = sabctools.Decoder(65536)
        decoder.expect("article", writer)
        response = feed(decoder, wire)[0]
        writer.close()

        assert response.crc is None, "a mismatch has to be reported"
        assert response.bytes_decoded == len(payload)
        assert open(writer.path, "rb").read() == payload, "the data is still written, for par2"

    @pytest.mark.parametrize("ypart", [b"=ypart begin=0 end=0", b"=ypart begin=4097", b"=ypart begin=8193 end=4096"])
    def test_invalid_part_offsets_fail_the_article(self, tmp_path, ypart):
        """With no usable offset there is nowhere to put the body, so nothing is written
        and the article is reported as bad"""
        payload = b"q" * 4096
        encoded, crc = sabctools.yenc_encode(payload)
        bad = (
            b"222 0 <test.bin-2>\r\n"
            b"=ybegin part=2 line=128 size=100000 name=test.bin\r\n"
            + ypart
            + b"\r\n"
            + encoded
            + f"\r\n=yend size={len(payload)} part=2 pcrc32={crc:08x}\r\n.\r\n".encode()
        )
        target = sabctools.FileWriter(str(tmp_path / "target.bin"))
        good = sabctools.FileWriter(str(tmp_path / "good.bin"))
        decoder = sabctools.Decoder(1 << 20)
        decoder.expect("bad", target)
        decoder.expect("good", good)
        responses = feed(decoder, bad + build_article(payload))
        target.close()
        good.close()

        assert [r.context for r in responses] == ["bad", "good"]
        assert responses[0].crc is None
        assert responses[0].sink_failed is False
        assert responses[0].sink_error is None
        assert responses[0].data is None
        assert os.path.getsize(target.path) == 0
        assert responses[1].crc == crc
        assert open(good.path, "rb").read() == payload

    def test_uu_falls_back_to_a_bytearray(self, writer):
        """uu carries no offsets, so there is nowhere to stream it to. The sink is
        ignored and the caller gets data as usual."""
        data = read_uu_file("logo_full.nntp")
        decoder = sabctools.Decoder(len(data))
        decoder.expect("article", writer)
        response = feed(decoder, bytes(data))[0]
        writer.close()

        assert response.format is sabctools.EncodingFormat.UU
        assert response.data is not None
        assert os.path.getsize(writer.path) == 0


class TestGarbageCollection:
    """Both types hold arbitrary Python objects now, so cycles through them are
    reachable and have to be collectable"""

    @staticmethod
    def live(cls) -> int:
        """How many instances of a type are still reachable.

        Counting instances rather than checking whether a remembered id() is gone:
        an address identifies an object only while it is alive, so a freed one is
        immediately available to the next allocation and an identity check reports
        whatever happens to land there. Which allocation wins the block is down to
        the platform allocator, so that spuriously fails on some platforms and not
        others while the collector is behaving identically on all of them.
        """
        return sum(1 for obj in gc.get_objects() if type(obj) is cls)

    def test_a_decoder_cycle_is_collected(self):
        gc.collect()
        before = self.live(sabctools.Decoder)

        decoder = sabctools.Decoder(4096)
        decoder.expect(decoder)  # decoder -> pending -> decoder
        assert self.live(sabctools.Decoder) == before + 1, "a live instance is not being counted"

        del decoder
        gc.collect()
        assert self.live(sabctools.Decoder) == before

    def test_a_response_cycle_is_collected(self):
        gc.collect()
        before = self.live(sabctools.NNTPResponse)

        data = bytes(read_plain_yenc_file("test_regular.yenc"))
        decoder = sabctools.Decoder(len(data))
        cycle = []
        decoder.expect(cycle)
        response = feed(decoder, data)[0]
        cycle.append(response)  # response -> context list -> response
        assert self.live(sabctools.NNTPResponse) == before + 1, "a live instance is not being counted"

        del response, cycle, decoder
        gc.collect()
        assert self.live(sabctools.NNTPResponse) == before

    def test_both_types_are_tracked(self):
        decoder = sabctools.Decoder(4096)
        assert gc.is_tracked(decoder)

    def test_the_sink_is_released_with_the_response(self, tmp_path):
        """A held sink reference would keep the file open past the article"""
        target = sabctools.FileWriter(str(tmp_path / "released.bin"))
        decoder = sabctools.Decoder(65536)
        before = sys.getrefcount(target)
        decoder.expect("article", target)
        response = feed(decoder, build_article(b"y" * 2000))[0]
        del response
        gc.collect()
        assert sys.getrefcount(target) == before
        target.close()


class TestInFlightAccounting:
    """A request stays in flight until its response reaches the caller. Counting only
    untouched requests reports a pipelined connection as idle while it is still
    receiving, and the caller then stops reading from the socket."""

    def test_a_partially_received_response_still_counts(self):
        data = bytes(read_plain_yenc_file("test_regular.yenc"))
        decoder = sabctools.Decoder(len(data) * 2)
        decoder.expect("first")
        decoder.expect("second")

        # Enough of the first response to start it, nowhere near enough to finish
        buffer = memoryview(decoder)
        buffer[:512] = data[:512]
        buffer.release()
        decoder.process(512)

        assert decoder.expected == 2, "the response being received is still in flight"
        assert decoder.pending == ("first", "second")

    def test_completed_but_uncollected_responses_count(self):
        data = bytes(read_plain_yenc_file("test_regular.yenc"))
        decoder = sabctools.Decoder(len(data) * 2)
        decoder.expect("first")
        decoder.expect("second")
        feed_without_collecting = memoryview(data + data)

        buffer = memoryview(decoder)
        buffer[: len(feed_without_collecting)] = feed_without_collecting
        buffer.release()
        decoder.process(len(feed_without_collecting))

        # Both finished, neither collected
        assert decoder.expected == 2
        assert decoder.pending == ("first", "second")

        collected = list(decoder)
        assert [response.context for response in collected] == ["first", "second"]
        assert decoder.expected == 0
        assert decoder.pending == ()

    def test_iterating_while_another_response_arrives(self):
        """Only finished responses come out, the rest stay pending in order"""
        first, second, third = (build_article(letter * 1000) for letter in (b"1", b"2", b"3"))
        decoder = sabctools.Decoder(1 << 20)
        for context in ("first", "second", "third"):
            decoder.expect(context)

        received = first + second[:500]
        buffer = memoryview(decoder)
        buffer[: len(received)] = received
        buffer.release()
        decoder.process(len(received))

        assert decoder
        assert len(decoder) == 1
        assert decoder.pending == ("first", "second", "third")
        assert [response.context for response in decoder] == ["first"]

        assert not decoder
        assert len(decoder) == 0
        assert decoder.expected == 2
        assert decoder.pending == ("second", "third")

        responses = feed(decoder, second[500:] + third)
        assert [(response.context, bytes(response.data)) for response in responses] == [
            ("second", b"2" * 1000),
            ("third", b"3" * 1000),
        ]
        assert decoder.pending == ()

    def test_the_article_being_received_is_reported_first(self):
        """The caller names the article a connection is fetching from this"""
        data = bytes(read_plain_yenc_file("test_regular.yenc"))
        decoder = sabctools.Decoder(len(data) * 2)
        decoder.expect("being received")
        decoder.expect("still queued")

        buffer = memoryview(decoder)
        buffer[:512] = data[:512]
        buffer.release()
        decoder.process(512)

        assert decoder.pending[0] == "being received"


@pytest.mark.parametrize("test_data", sorted(glob.glob("tests/yencfiles/*.yenc")), ids=lambda p: os.path.basename(p))
def test_sink_and_bytearray_agree(test_data, tmp_path):
    """Every yenc file decoded both ways, must agree"""
    data = open(test_data, "rb").read()
    size = max(1024, len(data) * 2)

    reference = feed(sabctools.Decoder(size), data)

    target = str(tmp_path / "sink.bin")
    writer = sabctools.FileWriter(target)

    # Preallocate as Assembler.open does, which marks the file sparse. Without it a
    # write past the end has to be materialised: NTFS zero-fills from the file's valid
    # data length to the write offset, so test_huge_size_1TiB_ypart tries to write a
    # terabyte and fails. APFS and ext4 make the hole implicitly, which is why skipping
    # this only shows up on Windows.
    needed = max((r.part_begin + len(r.data) for r in reference if r.data), default=0)
    if needed:
        writer.preallocate(needed)

    decoder = sabctools.Decoder(size)
    for _ in range(max(1, len(reference))):
        decoder.expect("article", writer)
    streamed = feed(decoder, data)
    writer.close()

    assert len(streamed) == len(reference), "different number of responses"

    for expected, actual in zip(reference, streamed):
        for attribute in (
            "bytes_decoded",
            "bytes_read",
            "crc",
            "crc_expected",
            "part_begin",
            "part_end",
            "part_size",
            "end_size",
            "file_size",
            "file_name",
            "status_code",
            "format",
            "baddata",
        ):
            # A streamed body with invalid =ypart offsets has nowhere to go, so the sink keeps
            # none of it, where the bytearray path keeps it to be appended
            if attribute == "bytes_decoded" and expected.part_size == 0 and b"\n=ypart " in data:
                assert actual.bytes_decoded == 0
                continue
            assert getattr(actual, attribute) == getattr(expected, attribute), attribute
        assert actual.sink_failed is False

        if expected.data is None:
            # Nothing was decoded either way, so there is nothing on disk to check
            assert actual.data is None
            continue

        if actual.data is not None:
            # uu carries no offsets, so a sink is ignored and both build a bytearray
            assert actual.format is sabctools.EncodingFormat.UU
            assert actual.data == expected.data
            continue

        if expected.part_size == 0:
            # No usable =ypart offsets, so the article fails and nothing is written
            assert actual.crc is None
            continue

        # Streamed: the same bytes have to be at the offset the headers gave, up to the
        # declared end, where a longer body is cut
        length = min(len(expected.data), expected.part_size)
        with open(target, "rb") as written:
            written.seek(expected.part_begin)
            assert written.read(length) == bytes(expected.data[:length])


class TestSinkError:
    """A failed write has to say what went wrong. A closed file means the job went away
    and the article can simply be fetched again; a full disk cannot be fixed that way
    and the caller has to be able to tell the two apart."""

    def test_a_closed_sink_reports_a_valueerror(self, tmp_path):
        target = sabctools.FileWriter(str(tmp_path / "closed.bin"))
        target.close()

        decoder = sabctools.Decoder(65536)
        decoder.expect("article", target)
        response = feed(decoder, build_article(b"x" * 5000))[0]

        assert response.sink_failed is True
        assert isinstance(response.sink_error, ValueError)
        assert not isinstance(response.sink_error, OSError), "a deleted job is not a disk error"

    def test_no_failure_leaves_it_none(self, writer):
        decoder = sabctools.Decoder(65536)
        decoder.expect("article", writer)
        response = feed(decoder, build_article(b"x" * 5000))[0]
        assert response.sink_failed is False
        assert response.sink_error is None

    def test_the_error_survives_being_held_across_the_response(self, tmp_path):
        """It is built mid-body and read after the response completes, so it has to be
        owned by the response rather than left in the raised-exception slot"""
        target = sabctools.FileWriter(str(tmp_path / "closed.bin"))
        target.close()

        decoder = sabctools.Decoder(1 << 20)
        decoder.expect("article", target)
        # Big enough to flush several times, so the error is produced early and then
        # has to survive the rest of the body being decoded
        response = feed(decoder, build_article(b"y" * (2 * 1024 * 1024)))[0]

        assert response.sink_error is not None
        gc.collect()
        assert str(response.sink_error)  # still usable after a collection


def expected_pieces(payload: bytes, begin: int, block_size: int) -> list[int]:
    """The CRC of each piece of payload between multiples of block_size in the file"""
    pieces = []
    position = begin
    while position < begin + len(payload):
        end = min((position // block_size + 1) * block_size, begin + len(payload))
        pieces.append(zlib.crc32(payload[position - begin : end - begin]))
        position = end
    return pieces


class TestBlockCrcs:
    payload = bytes(range(256)) * 300

    @pytest.mark.parametrize("sink", [False, True])
    @pytest.mark.parametrize("begin, block_size", [(0, 4096), (1000, 4096), (5000, 768), (0, 1 << 20), (3, 4)])
    @pytest.mark.parametrize("chunk", [0, 997])
    def test_split_at_block_boundaries(self, tmp_path, sink, begin, block_size, chunk):
        target = sabctools.FileWriter(str(tmp_path / "target.bin")) if sink else None
        decoder = sabctools.Decoder(1 << 20)
        decoder.expect("article", target, block_size=block_size)

        wire = build_article(self.payload, begin=begin, total=begin + len(self.payload) + 100)
        response = feed(decoder, wire, chunk)[0]
        if target:
            target.close()

        assert response.block_size == block_size
        assert response.block_crcs == expected_pieces(self.payload, begin, block_size)
        assert response.crc == zlib.crc32(self.payload)

    @pytest.mark.parametrize("sink", [False, True])
    @pytest.mark.parametrize("chunk", [0, 37])
    def test_more_pieces_than_the_headers_allow_for(self, tmp_path, sink, chunk):
        """The pieces are dropped, but the article's CRC still covers every byte in order.
        Only a body without a size can outgrow the room kept for its pieces: one with a
        range is cut to it."""
        encoded, crc = sabctools.yenc_encode(self.payload)
        wire = (
            b"222 0 <test.bin>\r\n"
            b"=ybegin line=128 size=0 name=test.bin\r\n"
            + encoded
            + f"\r\n=yend size=0 crc32={crc:08x}\r\n.\r\n".encode()
        )
        target = sabctools.FileWriter(str(tmp_path / "target.bin")) if sink else None
        decoder = sabctools.Decoder(1 << 20)
        decoder.expect("article", target, block_size=16)
        response = feed(decoder, wire, chunk)[0]
        if target:
            target.close()

        assert response.bytes_decoded == len(self.payload)
        assert response.block_crcs is None
        assert response.crc == zlib.crc32(self.payload)

    @pytest.mark.parametrize("sink", [False, True])
    @pytest.mark.parametrize("ypart", [b"=ypart begin=0 end=0", b"=ypart begin=4097", b"=ypart begin=8193 end=4096"])
    def test_none_without_valid_part_offsets(self, tmp_path, sink, ypart):
        encoded, crc = sabctools.yenc_encode(self.payload)
        wire = (
            b"222 0 <test.bin-2>\r\n"
            b"=ybegin part=2 line=128 size=100000 name=test.bin\r\n"
            + ypart
            + b"\r\n"
            + encoded
            + f"\r\n=yend size={len(self.payload)} part=2 pcrc32={crc:08x}\r\n.\r\n".encode()
        )
        target = sabctools.FileWriter(str(tmp_path / "target.bin")) if sink else None
        decoder = sabctools.Decoder(1 << 20)
        decoder.expect("article", target, block_size=4096)
        response = feed(decoder, wire)[0]
        if target:
            target.close()

        assert response.block_crcs is None
        if sink:
            assert response.crc is None
        else:
            assert response.crc == zlib.crc32(self.payload)

    def test_none_without_a_block_size(self):
        decoder = sabctools.Decoder(1 << 20)
        decoder.expect("article")
        response = feed(decoder, build_article(self.payload))[0]
        assert response.block_crcs is None
        assert response.crc == zlib.crc32(self.payload)

    def test_a_bad_crc_still_reports_the_pieces(self):
        decoder = sabctools.Decoder(1 << 20)
        decoder.expect("article", block_size=4096)
        response = feed(decoder, build_article(self.payload, crc=0))[0]
        assert response.crc is None
        assert response.block_crcs == expected_pieces(self.payload, 0, 4096)

    def test_uu_has_none(self):
        data = read_uu_file("logo_full.nntp")
        decoder = sabctools.Decoder(len(data))
        decoder.expect("article", block_size=4096)
        response = feed(decoder, bytes(data))[0]
        assert response.format is sabctools.EncodingFormat.UU
        assert response.block_crcs is None

    def test_negative_block_size_is_refused(self):
        with pytest.raises(ValueError):
            sabctools.Decoder(1024).expect("article", block_size=-1)


class TestInUse:
    def test_a_new_writer_is_not_in_use(self, writer):
        assert writer.in_use is False

    def test_a_python_reference_does_not_count(self, writer):
        held = [writer, writer]
        assert writer.in_use is False
        del held

    def test_in_use_from_expect_until_the_response_completes(self, writer):
        decoder = sabctools.Decoder(64 * 1024)
        decoder.expect("article", writer)
        assert writer.in_use is True

        wire = memoryview(build_article(b"z" * (512 * 1024)))
        buffer = memoryview(decoder)
        count = min(len(buffer), len(wire) // 2)
        buffer[:count] = wire[:count]
        buffer.release()
        decoder.process(count)
        assert writer.in_use is True, "the body is still arriving"

        responses = feed(decoder, bytes(wire[count:]))
        assert len(responses) == 1
        assert writer.in_use is False, "the response is complete but still held"

    def test_counts_every_request_into_the_same_file(self, writer):
        decoder = sabctools.Decoder(1 << 20)
        decoder.expect("first", writer)
        decoder.expect("second", writer)

        feed(decoder, build_article(b"x" * 1000))
        assert writer.in_use is True, "the second request is still pending"

        feed(decoder, build_article(b"y" * 1000, begin=1000))
        assert writer.in_use is False

    def test_dropping_the_decoder_releases_it(self, writer):
        decoder = sabctools.Decoder(64 * 1024)
        decoder.expect("pending", writer)
        decoder.expect("arriving", writer)
        wire = build_article(b"z" * (512 * 1024))
        buffer = memoryview(decoder)
        buffer[:1024] = wire[:1024]
        buffer.release()
        decoder.process(1024)
        assert writer.in_use is True

        del decoder
        gc.collect()
        assert writer.in_use is False

    def test_a_none_sink_does_not_count(self, writer):
        decoder = sabctools.Decoder(4096)
        decoder.expect("article", None)
        assert writer.in_use is False


class TestMd5Of16k:
    payload = bytes(range(256)) * 300

    @pytest.mark.parametrize("size", [1, 1000, 16383, 16384, 16385, 76800])
    def test_matches_hashlib(self, writer, size):
        payload = self.payload[:size]
        decoder = sabctools.Decoder(1 << 20)
        decoder.expect("article", writer)
        response = feed(decoder, build_article(payload, total=len(payload) + 100))[0]
        assert response.md5of16k == hashlib.md5(payload[:16384]).digest()

    def test_split_across_reads_at_every_offset_in_the_first_16k(self, writer):
        payload = self.payload[:20000]
        wire = build_article(payload)
        body_start = wire.index(b"\r\n", wire.index(b"=ypart")) + 2
        encoded_16k = len(sabctools.yenc_encode(payload[:16384])[0])
        expected = hashlib.md5(payload[:16384]).digest()
        decoder = sabctools.Decoder(1 << 20)
        for split in range(body_start, body_start + encoded_16k + 1):
            decoder.expect(split, writer)
            responses = feed(decoder, wire[:split]) + feed(decoder, wire[split:])
            assert responses[0].md5of16k == expected, split

    def test_reported_with_a_bad_crc(self, writer):
        payload = self.payload[:1000]
        decoder = sabctools.Decoder(1 << 20)
        decoder.expect("article", writer)
        response = feed(decoder, build_article(payload, crc=0))[0]
        assert response.crc is None
        assert response.md5of16k == hashlib.md5(payload).digest()

    def test_none_when_the_part_does_not_start_the_file(self, writer):
        decoder = sabctools.Decoder(1 << 20)
        decoder.expect("article", writer)
        response = feed(decoder, build_article(self.payload[:1000], begin=1))[0]
        assert response.md5of16k is None

    def test_none_without_a_sink(self):
        decoder = sabctools.Decoder(1 << 20)
        decoder.expect("article")
        response = feed(decoder, build_article(self.payload[:1000]))[0]
        assert response.bytes_decoded == 1000
        assert response.md5of16k is None


class TestExpectedPart:
    payload = b"p" * 4096

    @pytest.mark.parametrize("streamed", [True, False])
    def test_another_part_is_not_kept(self, tmp_path, streamed):
        target = sabctools.FileWriter(str(tmp_path / "target.bin")) if streamed else None
        decoder = sabctools.Decoder(1 << 20)
        decoder.expect("foreign", target, block_size=4096, part=11)
        decoder.expect("good", target, part=2)
        wire = build_article(self.payload, begin=4096 * 345, total=1 << 30, part=346)
        wire += build_article(self.payload, begin=4096, total=1 << 30, part=2)
        foreign, good = feed(decoder, wire)
        if target:
            target.close()

        assert foreign.part == 346
        assert foreign.bytes_decoded == 0
        assert foreign.data is None
        assert foreign.crc is None
        assert foreign.block_crcs is None
        assert foreign.sink_failed is False
        assert good.part == 2
        assert good.crc == zlib.crc32(self.payload)
        if streamed:
            assert os.path.getsize(target.path) == 4096 * 2
        else:
            assert good.data == self.payload

    @pytest.mark.parametrize("streamed", [True, False])
    @pytest.mark.parametrize("size, kept", [(40960, True), (40961, False), (None, False), (0, False)])
    def test_another_part_is_kept_with_the_expected_size(self, tmp_path, size, kept, streamed):
        target = sabctools.FileWriter(str(tmp_path / "target.bin")) if streamed else None
        decoder = sabctools.Decoder(1 << 20)
        decoder.expect("renumbered", target, part=2, size=size)
        decoder.expect("matching", target, part=2, size=size)
        wire = build_article(self.payload, begin=8192, total=40960, part=3)
        wire += build_article(self.payload, begin=4096, total=1 << 30, part=2)
        renumbered, matching = feed(decoder, wire)
        if target:
            target.close()

        assert (renumbered.crc is not None) is kept
        assert renumbered.bytes_decoded == (4096 if kept else 0)
        assert matching.crc == zlib.crc32(self.payload)

    def test_a_size_without_a_part_is_unused(self):
        decoder = sabctools.Decoder(1 << 20)
        decoder.expect("article", size=1)
        assert feed(decoder, build_article(self.payload, part=9))[0].crc is not None

    @pytest.mark.parametrize("part", [None, 0])
    def test_without_a_part_nothing_is_checked(self, part):
        decoder = sabctools.Decoder(1 << 20)
        decoder.expect("foreign", part=2)
        decoder.expect("unchecked", part=part)
        foreign, unchecked = feed(decoder, build_article(self.payload, part=9) * 2)
        assert foreign.crc is None
        assert unchecked.part == 9
        assert unchecked.crc == zlib.crc32(self.payload)

    def test_a_single_part_article_is_not_checked(self):
        encoded, crc = sabctools.yenc_encode(self.payload)
        wire = (
            b"222 0 <single>\r\n"
            + f"=ybegin line=128 size={len(self.payload)} name=single.bin\r\n".encode()
            + encoded
            + f"\r\n=yend size={len(self.payload)} crc32={crc:08x}\r\n.\r\n".encode()
        )
        decoder = sabctools.Decoder(1 << 20)
        decoder.expect("article", part=2)
        response = feed(decoder, wire)[0]
        assert response.part == 0
        assert response.crc == crc
