
SABCTools - C implementations of functions for use within SABnzbd
===============================

This module implements the main sets of C implementations that are used within SABnzbd: 
* yEnc decoding and encoding using SIMD routines
* CRC32 calculations
* Non-blocking SSL-socket reading
* Positional file writing
* Marking files as sparse

Of course, they can also be used in any other application.

## yEnc decoding and encoding using SIMD routines
yEnc decoding and encoding performed by using [rapidyenc](https://github.com/animetosho/rapidyenc) from animetosho,
which utilizes x86/ARM/RISC-V SIMD optimised routines if such CPU features are available.

## CRC32 calculations
Also from rapidyenc, which uses the `crcutil` library and a PCLMULQDQ/ARMv8-CRC folding
approach for very fast CRC calculations.

The pinned rapidyenc commit is in `CMakeLists.txt`.

## Non-blocking SSL-socket reading
When Python reads data from a non-blocking SSL socket, it is limited to receiving 16K data at once. This module implements a patched version that can read as much data is available at once.
For more details, see the [cpython pull request](https://github.com/python/cpython/pull/31492).

## Positional file writing
`sabctools.FileWriter` opens a file for writing at absolute offsets, which several threads can do at once without holding a lock:
```python
writer = sabctools.FileWriter(path)
writer.preallocate(size)    # set the length, marking the file sparse where needed
writer.write(data, offset)  # short writes are retried internally
writer.close()              # idempotent, and waits for writes still in flight
```
It owns its own descriptor, so nothing outside can close it while a write is in progress. On Windows the writes use `WriteFile` with an `OVERLAPPED` offset, because `os.pwrite` is not available there.

Up to 32 files are held open, which `sabctools.set_max_open_files(count)` changes. Past that the least recently used idle ones are closed. Files in use never are, so more can be open while that many are busy. The next write, `preallocate()` or `size` reopens the file. Reopening never creates a file: when it was deleted in the meantime, it raises `FileNotFoundError`. So the path must keep naming the same file until `close()`: do not rename, move or replace it, and do not change the working directory if the path is relative.

`sabctools.write_stats(reset=True)` returns totals for every write through every `FileWriter` and zeroes them, so consecutive calls carve the writes into intervals. Without `reset` it is a plain read of the totals since import — `count`, `bytes`, `nanos` spent inside the write itself, and `max_nanos` for the slowest one. Only `write()` is timed, and closing a file does not subtract what it wrote.

The decoder can write into one directly: pass a `FileWriter` as the `sink` argument of `Decoder.expect(context, sink)`, and each decoded body is written at the offset given by its yEnc headers rather than returned as a `bytearray`.

## Marking files as sparse
Uses Windows specific system calls to mark files as sparse and set the desired size.
On other platforms the same is achieved by calling `truncate`.
Superseded by `FileWriter.preallocate`, but kept for existing callers.

## par2 verification and repair
Verifies and repairs par2 sets in-process using [par2cmdline](https://github.com/Parchive/par2cmdline),
with [ParPar](https://github.com/animetosho/ParPar)'s engines for the Reed Solomon and hashing work,
so callers get typed results instead of having to parse the par2 tool's output.

```python
repairer = sabctools.Par2Repairer("set.par2", extrafiles=[...], basepath="/downloads/job")
repairer.progress_callback = lambda stage, filename, percent: ...
repairer.load()
repairer.verify()
if not repairer.repair_possible:
    shortfall = repairer.missing_block_count - repairer.recovery_block_count
    # ...fetch that many more blocks, then feed the new files in and repair
    # without verifying a second time:
    repairer.load_more(["set.vol000+200.par2"])
repairer.repair()
```

`load_more()` exists so that a repairer can be kept alive across a "not enough recovery blocks,
go and fetch more" cycle: only the new packets are read, and the next `repair()` re-checks
whether it now has enough blocks without repeating the verification pass.

The par2cmdline and ParPar commits it uses are pinned in `CMakeLists.txt`.

## Utility functions
Use `sabctools.bytearray_malloc(size)` to get an `bytearray` that is uninitialized (not set to `0`'s). 
This is much faster than the built-in `bytearray(size)` because the data inside the new `bytearray` will be whatever is present in the memory block.

Use `sabctools.rarfile_rar3_s2k` as a native replacement for `rarfile` via `rarfile.rar3_s2k = sabctools.rarfile_rar3_s2k`.   
It provides a significant speed increase for decrypting RAR4 headers when the password length exceeds 28 characters.

# Installing

As simple as running:
```
pip install sabctools --upgrade
```
When you want to compile from sources, you can run in the `sabctools` directory:
```
pip install .
```

> [!NOTE]
> You need a compiler that supports at least C++17 to compile the extension.

## SIMD detection

To see which SIMD set was detected on your system, run:
```
python -c "import sabctools; print(sabctools.simd);"
```

The CRC32 routines are selected independently of the yEnc ones, so they can report a
different set:
```
python -c "import sabctools; print(sabctools.crc_simd);"
```
Either is empty when no accelerated implementation was available for this CPU and a
generic one is in use.

## OpenSSL detection

To see if we could link to OpenSSL library on your system, run:
```
python -c "import sabctools; print(sabctools.openssl_linked);"
```

# Testing

For testing we use `pytest` (install via `pip install --group test`) and test can simply be executed by browsing to the `sabctools` directory and running:
```
pytest
```
Note that tests can fail if `git` modified the line endings of data files when checking out the repository!