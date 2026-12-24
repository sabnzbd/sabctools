import io
import os
import sys
from io import BytesIO

import pytest
import glob

import sabctools
from tests.testsupport import (
    correct_unknown_encoding,
    python_yenc,
    read_pickle,
    read_plain_yenc_file,
    read_uu_file,
    sabctools_yenc_wrapper,
    uu,
)


@pytest.mark.parametrize(
    "filename",
    ["test_regular.yenc", "test_regular_2.yenc"],
)
def test_regular(filename: str):
    data_plain = read_plain_yenc_file(filename)
    assert python_yenc(data_plain) == sabctools_yenc_wrapper(data_plain)


def test_partial():
    data_plain = read_plain_yenc_file("test_partial.yenc")
    decoded_data, filename, filesize, begin, size, crc_correct = sabctools_yenc_wrapper(data_plain)
    assert filename == "90E2Sdvsmds0801dvsmds90E.part06.rar"
    assert filesize == 49152000
    assert begin == 15360000
    assert size == 384000
    assert crc_correct is None
    assert len(decoded_data) == 549


def test_special_chars():
    data_plain = read_plain_yenc_file("test_special_chars.yenc")
    # We only compare the data and the filename
    assert python_yenc(data_plain) == sabctools_yenc_wrapper(data_plain)

    data_plain = read_plain_yenc_file("test_special_utf8_chars.yenc")
    # We only compare the data and the filename
    assert python_yenc(data_plain) == sabctools_yenc_wrapper(data_plain)


def test_bad_crc():
    data_plain = read_plain_yenc_file("test_bad_crc.yenc")
    # We only compare the data and the filename
    assert python_yenc(data_plain) == sabctools_yenc_wrapper(data_plain)


def test_bad_crc_end():
    data_plain = read_plain_yenc_file("test_bad_crc_end.yenc")
    _, _, _, _, _, crc = sabctools_yenc_wrapper(data_plain)
    assert crc is None


def test_no_filename():
    data_plain = read_plain_yenc_file("test_no_name.yenc")
    _, filename, _, _, _, _ = sabctools_yenc_wrapper(data_plain)
    assert filename is None


def test_padded_crc():
    data_plain = read_plain_yenc_file("test_padded_crc.yenc")
    assert python_yenc(data_plain) == sabctools_yenc_wrapper(data_plain)


@pytest.mark.parametrize(
    "filename",
    [
        "test_end_after_filename.yenc",
        "test_end_after_ypart.yenc",
    ],
)
def test_end_after(filename: str):
    data_plain = read_plain_yenc_file(filename)
    decoded_data, _, _, _, _, _ = sabctools_yenc_wrapper(data_plain)
    assert decoded_data is None


def test_ref_counts():
    """Note that sys.getrefcount itself adds another reference!"""
    # In Python 3.14+, getrefcount returns 1, in earlier versions it returns 2
    expected_refcount = 1 if sys.version_info >= (3, 14) else 2

    # Test regular case
    data_plain = read_plain_yenc_file("test_regular.yenc")
    data_out, filename, _filesize, begin, end, crc_correct = sabctools_yenc_wrapper(data_plain)

    assert sys.getrefcount(data_plain) == expected_refcount
    assert sys.getrefcount(data_out) == expected_refcount
    assert sys.getrefcount(filename) == expected_refcount
    assert sys.getrefcount(begin) == expected_refcount
    assert sys.getrefcount(end) == expected_refcount
    assert sys.getrefcount(crc_correct) == expected_refcount

    # Test further processing
    data_plain = read_plain_yenc_file("test_bad_crc_end.yenc")
    _, _, _, _, _, crc = sabctools_yenc_wrapper(data_plain)
    assert crc is None
    assert sys.getrefcount(data_plain) == expected_refcount


@pytest.mark.parametrize(
    "filename",
    sorted(glob.glob("tests/yencfiles/crc_*")),
)
def test_crc_pickles(filename: str):
    data_plain = read_pickle(filename)
    assert python_yenc(data_plain) == sabctools_yenc_wrapper(data_plain)


@pytest.mark.parametrize(
    "filename",
    sorted(glob.glob("tests/yencfiles/small_file*")),
)
def test_small_file_pickles(filename: str):
    data_plain = read_pickle(filename)
    assert python_yenc(data_plain) == sabctools_yenc_wrapper(data_plain)


@pytest.mark.parametrize(
    "code",
    [
        # Article
        223,  # stat
        412,  # No newsgroup selected
        423,  # No article with that number
        420,  # No newsgroup selected
        430,  # Article not found
        # Auth
        281,  # Authentication accepted
        381,  # Password required
        481,  # Authentication failed/rejected
        482,  # Authentication commands issued out of sequence
        # Generic
        500,  # Unknown command
        501,  # Syntax error
        502,  # Command unavailable
        503,  # Not supported
    ],
)
def test_nntp_not_multiline(code: int):
    line = bytes(f"{code} 0 <message-id>\r\n", encoding="utf-8")
    input = BytesIO(line)
    decoder = sabctools.Decoder(len(line))
    n = input.readinto(decoder)
    decoder.process(n)
    response = next(decoder, None)
    assert response
    assert response.data is None
    assert response.status_code == code


def test_no_status_line():
    line = b".\r\n"
    decoder = sabctools.Decoder(len(line))
    n = BytesIO(line).readinto(decoder)
    decoder.process(n)
    response = next(decoder, None)
    assert response
    assert response.status_code == 0
    assert response.message is None


def test_head():
    data_plain = read_plain_yenc_file("test_head.yenc")
    input = BytesIO(data_plain)
    decoder = sabctools.Decoder(len(data_plain))
    n = input.readinto(decoder)
    decoder.process(n)

    response = next(decoder, None)
    assert response
    assert response.data is None
    assert response.status_code == 221
    assert response.lines is not None
    assert len(response.lines) == 13
    assert "X-Received-Bytes: 740059" in response.lines


def test_capabilities():
    data_plain = read_plain_yenc_file("capabilities.yenc")
    input = BytesIO(data_plain)
    decoder = sabctools.Decoder(len(data_plain))
    n = input.readinto(decoder)
    decoder.process(n)

    response = next(decoder, None)
    assert response
    assert response.data is None
    assert len(response.lines) == 2
    assert "VERSION 1" in response.lines
    assert "AUTHINFO USER PASS" in response.lines


def test_article():
    data_plain = read_plain_yenc_file("test_article.yenc")
    input = BytesIO(data_plain)
    decoder = sabctools.Decoder(len(data_plain))
    n = input.readinto(decoder)
    decoder.process(n)

    response = next(decoder, None)
    assert response
    assert response.data
    assert response.status_code == 220
    assert response.lines is not None
    assert len(response.lines) == 13
    assert "X-Received-Bytes: 740059" in response.lines
    assert len(response.data) == 716800


def test_streaming():
    BUFFER_SIZE = 1024
    yenc_files = ["test_regular_2.yenc"] * 5 + ["test_special_utf8_chars.yenc"]
    responses = []

    # Read in chunks like a network
    input = io.BytesIO()
    for filename in yenc_files:
        input.write(read_plain_yenc_file(filename))
    input.seek(0)

    decoder = sabctools.Decoder(BUFFER_SIZE)
    while (n := input.readinto(decoder)) != 0:
        decoder.process(n)

    for response in decoder:
        responses.append(response)

    assert len(responses) == len(yenc_files)

    for i, dec in enumerate(responses):
        assert dec.status_code in (220, 222)
        assert python_yenc(read_plain_yenc_file(yenc_files[i])) == (
            dec.data,
            correct_unknown_encoding(dec.file_name),
            dec.file_size,
            dec.part_begin,
            dec.part_size,
            dec.crc,
        )


def test_uu():
    data_plain = read_uu_file("logo_full.nntp")
    input = BytesIO(data_plain)
    decoder = sabctools.Decoder(len(data_plain))
    n = input.readinto(decoder)
    decoder.process(n)
    response = next(decoder, None)
    assert response
    assert response.data
    assert response.lines is None
    assert response.file_name == "logo-full.svg"
    assert response.file_size == 2184
    assert response.crc == 0x6BC2917D


def test_uu_no_filename():
    data_plain = read_uu_file("logo_full.nntp")
    data_plain = data_plain.replace(b"begin 644 logo-full.svg", b"begin 644")
    input = BytesIO(data_plain)
    decoder = sabctools.Decoder(len(data_plain))
    n = input.readinto(decoder)
    decoder.process(n)
    response = next(decoder, None)
    assert response
    assert response.file_name is None


@pytest.mark.parametrize(
    "length",
    range(1, 46),
)
def test_uu_length(length: int):
    expected = os.urandom(length)
    parts = [b"222 0 <foo@bar>\r\n", uu(expected), b"\r\n" b".\r\n"]
    data_plain = b"".join(parts)
    input = BytesIO(data_plain)
    decoder = sabctools.Decoder(len(data_plain))
    n = input.readinto(decoder)
    decoder.process(n)
    response = next(decoder, None)
    assert response
    assert response.format is sabctools.EncodingFormat.UU
    assert response.bytes_decoded
    assert response.data == expected


# Tests for super-invalid inputs to ensure decoder doesn't crash


@pytest.mark.parametrize(
    "filename",
    [
        # Protocol/Status edge cases
        "test_invalid_status_code.yenc",  # Non-numeric status code
        "test_truncated_status.yenc",  # Incomplete status line
        "test_empty_file.yenc",  # Empty file
        "test_only_newlines.yenc",  # Only newlines
        # Malformed yEnc headers
        "test_malformed_ybegin.yenc",  # ybegin missing required fields
        "test_negative_size.yenc",  # Negative size value
        "test_huge_size.yenc",  # Extremely large size
        "test_huge_size_1TiB.yenc",  # Extremely large size (1 TB)
        "test_double_ybegin.yenc",  # Two ybegin lines
        # Structure violations
        "test_missing_yend.yenc",  # ybegin without yend
        "test_ypart_without_ybegin.yenc",  # ypart before ybegin
        "test_ypart_invalid_range.yenc",  # ypart begin > end
        "test_part_exceeds_limit.yenc",  # Part size > 10MB limit
        # Special characters & encoding
        "test_non_ascii_everywhere.yenc",  # UTF-8/Chinese characters
        "test_only_dots.yenc",  # Dot-stuffing edge case
        "test_invalid_escape.yenc",  # Invalid escape sequences
        # CRC edge cases (tested separately due to additional assertions)
        "test_extremely_long_crc.yenc",  # CRC exceeding 64-bit
    ],
)
def test_invalid_inputs_no_crash(filename: str):
    """Test that decoder handles super-invalid inputs gracefully without crashing."""
    data_plain = read_plain_yenc_file(filename)
    input = BytesIO(data_plain)
    decoder = sabctools.Decoder(len(data_plain))
    n = input.readinto(decoder)
    decoder.process(n)

    # Basic check: decoder should not crash
    assert decoder is not None


@pytest.mark.parametrize(
    "ypart",
    [
        b"begin=99999999999999999999 end=99999999999999999999",
        b"begin=0 end=9",
        b"begin=abc end=9",
        b"begin=10 end=1",
    ],
)
def test_invalid_ypart_resets_offsets(ypart: bytes):
    """An unusable =ypart after a =ybegin without part= must not leave the =ybegin values behind"""
    data_plain = (
        b"220 0 <message-id>\r\n"
        b"=ybegin line=128 size=9 name=test.bin\r\n"
        b"=ypart " + ypart + b"\r\n"
        b"test data\r\n"
        b"=yend size=9 crc32=00000000\r\n"
        b".\r\n"
    )
    decoder = sabctools.Decoder(1024)
    n = BytesIO(data_plain).readinto(decoder)
    decoder.process(n)
    response = next(decoder)
    assert response.part_begin == 0
    assert response.part_end == 0
    assert response.part_size == 0


def test_offsets_beyond_32_bits():
    data_plain = read_plain_yenc_file("test_huge_size_1TiB_ypart.yenc")
    decoder = sabctools.Decoder(len(data_plain) * 2)
    n = BytesIO(data_plain).readinto(decoder)
    decoder.process(n)
    response = next(decoder)
    assert response.part_begin == 1024**4
    assert response.part_end == 1024**4 + 9
    assert response.part_size == 9


def test_largest_part_size():
    data_plain = (
        b"220 0 <message-id>\r\n"
        b"=ybegin part=1 line=128 size=9 name=test.bin\r\n"
        b"=ypart begin=1 end=9223372036854775807\r\n"
        b"test data\r\n"
        b"=yend size=9 crc32=00000000\r\n"
        b".\r\n"
    )
    decoder = sabctools.Decoder(1024)
    n = BytesIO(data_plain).readinto(decoder)
    decoder.process(n)
    response = next(decoder)
    assert response.part_size == 2**63 - 1
    assert response.bytes_decoded == 9


def test_exceeds_size_limit():
    size = 20 * 1024 * 1024
    output, crc = sabctools.yenc_encode(b"\x00" * size)
    parts = [
        b"222 0 <foo@bar>\r\n" b"=ybegin part=1 total=1 line=128 size=%d name=helloworld\r\n" % size,
        b"=ypart begin=1 end=%d\r\n" % size,
        output,
        b"\r\n=yend size=%d pcrc32=%s\r\n" % (size, hex(crc).encode()[2:]),
        b".\r\n",
    ]
    # The next request on the connection must still come through
    data_plain = b"".join(parts) + b"223 0 <next@bar>\r\n"
    input = BytesIO(data_plain)
    decoder = sabctools.Decoder(256 * 1024)
    decoder.expect("big")
    decoder.expect("next")
    responses = []
    while n := input.readinto(decoder):
        decoder.process(n)
        responses.extend(decoder)

    assert [response.context for response in responses] == ["big", "next"]
    big, following = responses
    assert big.data is None
    assert big.bytes_decoded == 0
    assert big.crc is None
    assert big.block_crcs is None
    assert following.status_code == 223


def test_invalid_crc_chars():
    """Test with non-hex characters in CRC field - crc_expected should be None."""
    data_plain = read_plain_yenc_file("test_invalid_crc_chars.yenc")
    input = BytesIO(data_plain)
    decoder = sabctools.Decoder(len(data_plain))
    n = input.readinto(decoder)
    decoder.process(n)
    response = next(decoder, None)
    assert response
    assert response.crc_expected is None


@pytest.mark.parametrize(
    "hex,expected",
    [
        ["ffffffffa95d3e50", 0xA95D3E50],
        ["fffffffa95d3e50", 0xA95D3E50],
        ["ffffffa95d3e50", 0xA95D3E50],
        ["fffffa95d3e50", 0xA95D3E50],
        ["ffffa95d3e50", 0xA95D3E50],
        ["fffa95d3e50", 0xA95D3E50],
        ["ffa95d3e50", 0xA95D3E50],
        ["fa95d3e50", 0xA95D3E50],
        ["a95d3e50", 0xA95D3E50],
        ["a95d3e5", 0xA95D3E5],
        ["a95d3e", 0xA95D3E],
        ["a95d3", 0xA95D3],
        ["a95d", 0xA95D],
        ["a95", 0xA95],
        ["a9", 0xA9],
        ["a", 0xA],
        ["", 0],
        ["12345678 ", 0x12345678],  # space at end
    ],
)
def test_parsing_crc(hex: str, expected: int):
    parts = [
        b"222 0 <foo@bar>\r\n"
        b"=ybegin part=1 total=1 line=128 size=12 name=helloworld\r\n"
        b"=ypart begin=1 end=12\r\n"
        b"r\x8f\x96\x96\x99J\xa1\x99\x9c\x96\x8eK\r\n"
        b"=yend size=12 pcrc32=%s\r\n" % hex.encode(),
        b".\r\n",
    ]
    data_plain = b"".join(parts)
    input = BytesIO(data_plain)
    decoder = sabctools.Decoder(len(data_plain))
    n = input.readinto(decoder)
    decoder.process(n)
    response = next(decoder, None)
    assert response
    assert response.crc_expected == expected


def test_no_reinitialization():
    decoder = sabctools.Decoder(0)
    with pytest.raises(RuntimeError, match="Decoder cannot be reinitialized"):
        decoder.__init__(100)


def sizeof_allocated_once(size: int) -> int:
    """sys.getsizeof of a bytearray that went through the same allocation sequence the
    decoder performs for a well-formed article, and nothing else: allocated at
    part_size + 64 by decode_yenc, then resized to bytes_decoded by Decoder_process.

    Reproducing the sequence rather than computing a capacity from the object header
    keeps this independent of how a given CPython lays out or over-allocates bytearrays.
    A buffer that was grown along the way ends up a different size."""
    reference = bytearray(size + 64)
    del reference[size:]
    return sys.getsizeof(reference)


@pytest.mark.parametrize(
    "filename",
    [
        "test_regular.yenc",
        "test_regular_2.yenc",
        "test_bad_crc.yenc",
        "test_padded_crc.yenc",
        "test_article.yenc",
    ],
)
def test_no_excess_allocation(filename: str):
    """The decoded bytearray is handed straight to the caller and kept for the lifetime
    of the article, so it must not hold on to a large over-allocation. It can never be
    given back later: PyByteArray_Resize only reallocates on a downsize below half the
    allocation, so anything allocated beyond bytes_decoded is retained permanently."""
    data_plain = read_plain_yenc_file(filename)
    input = BytesIO(data_plain)
    decoder = sabctools.Decoder(len(data_plain))
    n = input.readinto(decoder)
    decoder.process(n)

    response = next(decoder, None)
    assert response
    assert response.data
    assert sys.getsizeof(response.data) == sizeof_allocated_once(len(response.data)), filename


@pytest.mark.parametrize("buffer_size", [1024, 64 * 1024, 512 * 1024, None])
def test_no_excess_allocation_multiple_responses(buffer_size):
    """Input regularly spans several responses, so the tail of one response sits in the
    same buffer as the whole of the next. That trailing data must not drive the size of
    this response's buffer: each response is allocated once, at part_size + 64, and
    never grown."""
    filenames = ["test_regular.yenc", "test_regular_2.yenc", "test_bad_crc.yenc", "test_padded_crc.yenc"]
    payload = b"".join(read_plain_yenc_file(f) for f in filenames)

    input = BytesIO(payload)
    decoder = sabctools.Decoder(buffer_size or len(payload))
    responses = []
    while (n := input.readinto(decoder)) != 0:
        decoder.process(n)
        responses.extend(decoder)

    assert len(responses) == len(filenames)
    for response, filename in zip(responses, filenames):
        assert response.data
        assert sys.getsizeof(response.data) == sizeof_allocated_once(len(response.data)), f"{filename} was reallocated"


@pytest.mark.parametrize("split_at", range(1, 8))
def test_article_terminator_split(split_at: int):
    """The yEnc decoder consumes the ".\\r\\n" terminator itself when the body runs to the
    end of the article without a =yend line. A network read may split the input part-way
    through that terminator, in which case the leading bytes are no longer in the buffer
    and cannot be backed up over. The response must still be completed."""
    data_plain = read_plain_yenc_file("test_missing_yend.yenc")

    # Reference: the whole article in a single read
    decoder = sabctools.Decoder(len(data_plain))
    decoder.process(BytesIO(data_plain).readinto(decoder))
    expected = next(decoder, None)
    assert expected
    assert expected.data

    decoder = sabctools.Decoder(len(data_plain))
    responses = []
    for part in (data_plain[:-split_at], data_plain[-split_at:]):
        input = BytesIO(part)
        n = input.readinto(decoder)
        decoder.process(n)
        responses.extend(decoder)

    # Splitting the read must not change the outcome
    assert len(responses) == 1
    assert responses[0].status_code == expected.status_code
    assert responses[0].data == expected.data
    assert responses[0].bytes_read == expected.bytes_read == len(data_plain)


class TestRingRewind:
    """The input ring is only rewound once its free tail has run down, not on every
    call. Rewinding eagerly costs nothing directly - on a yEnc stream the remainder is
    almost always empty, so it is a pointer reset rather than a memmove - but it wipes
    the consumed region in front of the read pointer between calls, and that region is
    where decoded output would live if the decoder ever writes in place."""

    SIZE = 256 * 1024

    @staticmethod
    def article(payload: bytes, begin: int, part: int, total: int) -> bytes:
        encoded, crc = sabctools.yenc_encode(payload)
        header = (
            f"222 0 <a-{part}>\r\n"
            f"=ybegin part={part} line=128 size={total} name=t.bin\r\n"
            f"=ypart begin={begin + 1} end={begin + len(payload)}\r\n"
        ).encode()
        return header + encoded + f"\r\n=yend size={len(payload)} part={part} pcrc32={crc:08x}\r\n.\r\n".encode()

    def feed(self, read_size: int):
        """Returns (free tail after each call, decoded bytes)"""
        payload = bytes(range(256)) * 2800  # ~700 KB, the usual article size
        count = 6
        total = len(payload) * count
        wire = b"".join(self.article(payload, i * len(payload), i + 1, total) for i in range(count))

        decoder = sabctools.Decoder(self.SIZE)
        for index in range(count):
            decoder.expect(index)

        free, decoded, position = [], bytearray(), 0
        while position < len(wire):
            buffer = memoryview(decoder)
            assert len(buffer) > 0, "the ring ran out of room, so the caller cannot make progress"
            chunk = min(len(buffer), read_size, len(wire) - position)
            buffer[:chunk] = wire[position : position + chunk]
            buffer.release()
            decoder.process(chunk)
            free.append(len(memoryview(decoder)))
            for response in decoder:
                decoded += response.data
            position += chunk
        return free, bytes(decoded)

    def test_the_ring_is_not_rewound_on_every_call(self):
        free, _ = self.feed(48 * 1024)
        assert len(set(free)) > 1, "the tail never moved, so the ring is being rewound every call"
        assert min(free) < self.SIZE, "the tail never ran down"

    def test_it_rewinds_before_the_tail_is_exhausted(self):
        """Otherwise the caller is handed a zero-length buffer and cannot make progress"""
        for read_size in (4096, 48 * 1024, 64 * 1024, self.SIZE):
            free, _ = self.feed(read_size)
            assert min(free) > 0, "read_size=%d left no room" % read_size

    def test_deferring_does_not_change_what_is_decoded(self):
        """The whole point is that this is invisible above the decoder"""
        reference = self.feed(self.SIZE)[1]
        for read_size in (1024, 4096, 48 * 1024, 100_000):
            assert self.feed(read_size)[1] == reference, "read_size=%d decoded differently" % read_size


def uu_decode_single(line: bytes) -> "sabctools.NNTPResponse":
    data_plain = b"".join([b"222 0 <foo@bar>\r\n", b"begin 644 f\r\n", line, b"\r\n", b"`\r\n", b"end\r\n", b".\r\n"])
    decoder = sabctools.Decoder(len(data_plain))
    n = BytesIO(data_plain).readinto(decoder)
    decoder.process(n)
    response = next(decoder, None)
    assert response
    assert response.format is sabctools.EncodingFormat.UU
    return response


def test_uu_declared_length_shorter_than_data():
    """Trailing junk after the declared length must not be decoded as data"""
    response = uu_decode_single(uu(b"A") + b"````````")
    assert response.data == b"A"
    assert not response.baddata


def test_uu_truncated_final_group():
    """Some encoders omit the trailing padding"""
    response = uu_decode_single(uu(b"A")[:3])
    assert response.data == b"A"
    assert not response.baddata


def test_uu_declared_length_not_encodable():
    """The length byte claims 3 bytes but the characters only encode 2"""
    response = uu_decode_single(uu(b"ABC")[:4])
    assert response.data == b"AB"
    assert response.baddata
