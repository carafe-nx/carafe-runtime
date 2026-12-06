# Runtime integration tests

The Win32 tests are standalone guest executables. They exercise the packaged
Wine/Horizon path through Windows APIs, without a launcher, Box64, or an Autorun
source checkout. The logging test runs on the Linux host against the extracted
logging module.

## Build the Win32 guests

Run this from the repository root with the `carafe-runtime-build:runtime` image
from [the Docker build](../../docker/README.md) already available. The command
works in PowerShell and POSIX shells.

```sh
docker run --rm --pull=never --mount "type=bind,source=${PWD},target=/work" --entrypoint sh carafe-runtime-build:runtime /work/tests/integration/build-win32-tests.sh
```

The script uses LLVM-MinGW and builds with C11 and warnings as errors. It writes
the executables to `out/integration/x86/` and `out/integration/x64/`. Pass a
container-side output directory as the sole argument to override that location.

## Run in Carafe Lab

Use the runtime package under test. Register each architecture directory as a
Lab input and select the executable and its architecture explicitly. Do not rely
on executable auto-detection. Run every test in both architectures. For the
guest-process test, leave both child executables next to each parent. Do not
launch the children directly. The parent runs both child architectures six
times by default and accepts a repeat count from 1 to 256.
For the packaged-font test, copy a valid TrueType font next to the executable
as `packaged-font.ttf` before packing. The font must be read from the package,
with no writable overlay copy masking it.
For the packaged-directory test, include `packaged-directory/marker.txt`
next to the executable and use a fresh writable overlay.

| Executable | Coverage | Result |
| --- | --- | --- |
| `overlapped-pipe-test.exe` | CARA-137. Preconnected and pending listen, isolated read cancellation, event selection, async byte delivery and peer closure. | `C:\cara137-pipe-result.txt`, or stderr if unavailable. |
| `guest-process-windows-test.exe` | CARA-138. Repeated x86 and x64 child startup and `CreateWindowExW` in the parent and children. | `C:\guest-window-results.txt`, or stderr if unavailable. |
| `child-working-directory-test.exe` | Process startup with an explicit working directory without a trailing separator and a subsequent relative file open. | stdout or stderr. |
| `section-memory-test.exe` | Repeated anonymous commit and decommit, shared sections across a backing boundary, failed fixed-address mapping and reuse, surviving views, and file-backed writeback and teardown. | stdout or stderr. |
| `directory-unicode-test.exe` | Case-insensitive UTF-16 names, supplementary characters, wildcard enumeration, independent cursors, restart, and a short native directory reply. | stdout or stderr. |
| `copy-identity-test.exe` | Distinct-file copy and exact or case/path-aliased self-copy without data loss. | stdout or stderr. |
| `file-rename-test.exe` | Move to a new name, reject a collision without replacement, and replace a file while preserving the source contents. | stdout or stderr. |
| `paint-queue-test.exe` | Paint delivery for a second window while the first is pending, queue ownership, nonremoving peek, validation and show-triggered paint. | stdout or stderr. |
| `packaged-font-test.exe` | Registers a private Win32 font stored in the read-only game package. | Exit code or stderr. |
| `packaged-directory-test.exe` | Rejects an attempt to create an existing packaged directory and checks that its files remain enumerable. | Exit code or stderr. |

These are short-lived console programs. Collect the result file or captured
stdout/stderr and the process exit status. Exit code 0 means pass. Do not use
Lab's game first-frame milestone as a pass criterion. Build success alone does
not verify Wine/Horizon behavior.

The old host harnesses extracted C implementations from patched Autorun sources.
This port tests guest-visible behavior instead. Fault injection into the old
backing allocator and copy backend, the newlib heap fixture, and Wine's full
directory vector fixture are not part of the guest suite. The native
[memory](../unit/memory/), [file system](../unit/file_system/) and
[windowing](../unit/windowing/) tests cover the corresponding module contracts
without extracting source. In particular, the fresh Horizon queue edge on
reinvalidation is checked at the module boundary. Windows may coalesce the
`QS_PAINT` edge while another window is pending, so the guest test checks the
second window's actual paint message.

## Run the host logging regression

```sh
docker run --rm --pull=never --mount "type=bind,source=${PWD},target=/work,readonly" --entrypoint python3 carafe-runtime-build:runtime /work/tests/integration/log_budget_test.py
```

The test needs Python, CMake, a native C compiler and about 512 MiB of temporary
disk space. It links the production logging module, fills both real sinks under
the default budget, and checks their sizes, one overflow marker per sink, reserved
urgent space and the final lifecycle records. Its temporary files are removed
when the run ends.

## Run the FEX lookup-cache lifetime regression

In the Arm64 Docker build image, pass the prepared FEX source from
`components/fex/build.sh` and a separate native build directory:

```sh
bash tests/integration/check-fex-lookup-lifetime.sh "$fex_source" "$fex_host_build"
```

Set `JOBS` to override the default of two Ninja build jobs. The script does not
require GNU Parallel.

The test creates and destroys a real FEX thread. When the overcommit
registry unregisters the cache, `mincore()` must still see its original
reservation. Releasing it first lets another thread reserve the same
address before the old registration is removed.
