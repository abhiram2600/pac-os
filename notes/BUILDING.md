# Building this

Everything here was found the hard way, after a toolchain that had worked
stopped working and took an hour to put back together. Nothing in it is
clever; it is written down so that hour is not spent twice.

## What has to be on the machine

- Python 3.11 or newer. The firmware build uses `match`, so the system
  Python 3.9 on macOS fails at import with a syntax error that looks like a
  broken checkout and is not.
- Homebrew `llvm` **and** Homebrew `lld`. These are separate formulae. The
  firmware links with `lld-link`, and recent `llvm` releases do not ship it.
  The symptom is every module failing with `error 7000: Failed to execute
  command` and, much further up the log, one line saying `lld-link: No such
  file or directory`.
- `dtc`, for the device tree.

## The two environment variables that matter

`CLANG_BIN` is the directory the firmware looks in for both the compiler and
the linker, so it has to be one directory containing both. When `llvm` and
`lld` are installed separately there is no such directory, so make one out
of symlinks:

    mkdir -p /tmp/llvmbin
    ln -sf /opt/homebrew/opt/llvm/bin/*  /tmp/llvmbin/
    ln -sf /opt/homebrew/opt/lld/bin/*   /tmp/llvmbin/
    export CLANG_BIN=/tmp/llvmbin/        # the trailing slash is required

`PYTHON_COMMAND` is what the EDK2 tool wrappers run. Point it at the 3.11
interpreter, or they will pick up whatever `python` means today.

## Python packages

In a virtual environment on 3.11:

    coloredlogs  edk2-pytool-extensions  regex  lz4

`lz4` is needed only by the last step, which compresses the finished
firmware. Without it the build reports success and produces no image, which
reads as a build that worked and did nothing.

## EDK2 base tools

Project Mu ships prebuilt base tools for several hosts, and macOS on ARM is
not one of them. They have to be built from source once:

    make -C Mu_Basecore/BaseTools/Source/C -j8

Then put both of these on PATH, in this order:

    Mu_Basecore/BaseTools/BinWrappers/PosixLike
    Mu_Basecore/BaseTools/Source/C/bin

The extdep check still prints an error about this host being unsupported.
It is not fatal and can be ignored once `build` is on PATH.

## Unset GITHUB_TOKEN

The kernel build restores a handful of headers that Apple's own source
archive omits, by fetching them from Apple's GitHub mirror. If a stale
`GITHUB_TOKEN` is in the environment, those requests come back 401 or 404
and the build stops with a traceback that says nothing about credentials.
Run the kernel build with `env -u GITHUB_TOKEN -u GH_TOKEN`.

## The order

    # firmware
    cd firmware
    python3 build_uefi.py -d stallion          # produces Mu-stallion.img

    # kernel and payload
    cd ../../UniXNU
    ./unixnu kernel
    UNIXNU_UNIQUE_CHIP_ID=<the board's seed> ./unixnu payload

The chip id is in `unixnu-device/unique-chip-id`; the payload build asks for
it on the command line rather than reading it, so it has to be passed.

## Getting it onto the phone

The firmware goes in the boot partition and is small. The payload is the
192 MiB volume holding the kernel, and it goes to `macosroot`, the partition
carved for it. It is written over adb rather than fastboot, because fastboot
has no name for that partition:

    adb push payload.img /data/local/tmp/payload.img
    adb shell "su -c 'dd if=/data/local/tmp/payload.img \
        of=/dev/block/by-name/macosroot bs=4M conv=fsync'"

Then verify it, by reading the first 192 MiB back and comparing digests.
A payload that wrote short is a boot that fails for no visible reason.

    fastboot flash boot Mu-stallion.img

Always restore the stock boot image afterwards. The phone has no other way
back.

## The trust cache

macOS will not run a binary off its own system volume unless that binary is
in a trust cache. The installer ships one per volume, and the loader does not
take them as they come: it wants them bundled, a count and then each module
copied byte for byte, which is what `bundle-ipsw-trust.py` produces.

    python3 scripts/bundle-ipsw-trust.py out.trustcache \
        out/ipsw/<build>/<os>.dmg.aea.trustcache \
        out/ipsw/<build>/<systemos>.dmg.aea.trustcache \
        out/ipsw/<build>/<app>.dmg.trustcache

Then pass the bundle to the payload with `--trust-cache`. Handing the raw
installer file over instead gets as far as the loader and no further: it
refuses the whole boot with "Compromised Data" and, before this was written
down, without saying which of a dozen checks had refused it.

The first module is the static cache; the kernel loads the rest as
engineering modules. For this build they hold 18568, 144 and 87 binaries.
