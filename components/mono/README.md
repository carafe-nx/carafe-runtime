# Wine Mono

Run `CARAFE_ENABLE_MONO=ON components/mono/build.sh [build-dir]` inside the Linux build
environment with curl, Python 3 and GNU coreutils and findutils. The default work directory is
`build/mono`. When disabled, the script leaves the work directory untouched.

The script verifies the pinned archive checksum before extracting the Win32 and Win64 runtime
files and their license. It keeps the verified archive, `.stamp` and the extracted `stage/`
tree in its work directory. Copy the contents of `stage/` into `out/layout/mono/`.
