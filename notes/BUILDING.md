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

    # config, then kernel and payload
    ./unixnu defconfig stallion_macos_defconfig

    # kernel and payload
    cd ../../UniXNU
    ./unixnu kernel
    UNIXNU_UNIQUE_CHIP_ID=<the board's seed> ./unixnu payload \
        --trust-cache ../pac-os/notes/stallion.trustcache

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

## The config trap, twice over

`.config` is a snapshot. Editing `configs/stallion_macos_defconfig` changes
nothing until it is applied, and applying it means naming it:

    ./unixnu defconfig stallion_macos_defconfig

`./unixnu defconfig` with no argument prints the list of available defconfigs
and exits successfully, having applied none of them. It cost a whole boot to
notice: the kernel built, the payload wrote, the phone booted, and the new
option had never reached the compiler. If a config change appears to have no
effect, check that the option is in `out/<board>/<os>/<board>/.config` before
looking anywhere else.

Neither the seed nor the trust cache is remembered between runs: both are
command-line arguments, and a payload built without the trust cache boots as
far as launchd and then has AMFI refuse it, with `trust_cache_init` reporting
`no external trust caches found (segment length is zero)` hundreds of lines
earlier. Check that line before suspecting the trust cache's contents.

## The arguments, all of them, in one place

None of the payload's inputs are remembered between runs, and all of them are
required. Leaving one out does not fail the build; it fails the boot, each in
its own misleading way. Reconstructing them once from a payload manifest was
enough, so they now live in `notes/rebuild.sh`:

    ./notes/rebuild.sh

which builds the kernel and then the payload with the unique chip id, the
bundled trust cache, the Data seed and the GPU addon. The firmware image does
not need rebuilding unless the firmware itself changed.

Two things that script has to do and that are easy to miss by hand:

- The build's sub-scripts run `python3`, not whatever interpreter started the
  build. On this machine that is the system 3.9, which has no `tomllib`, and
  the failure is an `ImportError` deep in a component build that reads like a
  broken checkout. The script puts 3.11 on PATH as `python3` for the whole
  run.
- `--gpu-addon` must be passed on every payload build, even when nothing about
  the addon changed. Without it the apfs boot shim never reaches the Data
  volume, and the boot dies in the mount phase with a SIGABRT that says
  nothing about addons.

Then the payload goes to `macosroot` and is read back and compared, because a
payload that wrote short is a boot that fails for no visible reason:

    adb push payload.img /data/local/tmp/payload.img
    adb shell "su -c 'dd if=/data/local/tmp/payload.img \
        of=/dev/block/by-name/macosroot bs=4M conv=fsync'"
    adb shell "su -c 'dd if=/dev/block/by-name/macosroot bs=4M count=48 \
        2>/dev/null | sha256sum'"   # against payload_sha256 in payload.json

`notes/capture.sh` flashes only the boot image. It does not touch the payload,
so the payload has to be written first, by hand, every time the kernel
changes.

## Booting without holding a process for half an hour

`capture.sh` flashes, waits for the phone, restores stock and reads the logs in
one run, which means a live process for 20 to 35 minutes. On a machine short of
memory that is the first thing reaped, and it has been killed twice mid-wait.
Nothing about the waiting needs a process: the phone falls into fastboot by
itself, and the log survives in pstore across the reboot. So the work splits:

    notes/flashboot.sh    gets to fastboot, flashes, reboots, exits -- about a minute
    notes/waitlog.sh      waits however long it takes, restores stock when it
                          finds fastboot, and reads pstore when Android is up

Run the second in a harness background task, never with `nohup` or `setsid`:
both die silently here, `setsid` because macOS does not have it. And check
whether a boot is running with `ps ax | grep -c "[c]apture.sh"`, not
`pgrep -f capture.sh`, which matches the checking command itself and cheerfully
reports a finished script as running.

Either script leaves the phone recoverable. `capture.sh` still works and is
still the simpler thing when memory is plentiful.

## Compiling the hooks is not building the payload

`scripts/build-stallion-hooks.py` is useful for checking that a change to the
board package compiles, and it is quick. **It does not put the result in the
payload.** Only `notes/rebuild.sh` does that, by rebuilding the kernel and then
the payload around it.

This cost a boot: a change was compiled with the hooks script, committed, and
then flashed without `rebuild.sh` in between -- and the flash succeeded, wrote
the payload, verified its digest and booted, all without complaint, because
everything was consistent. It was simply consistent with the *previous* build.

The only thing that catches it is the digest in `payload.json`, which is
printed before writing: **if it has not changed since the last flash, the
change being tested is not in the image.** Worth comparing every time, since
the failure is otherwise silent and looks exactly like the change having had no
effect -- which, on a project where most changes have no visible effect, is the
worst possible disguise.

## A changed payload digest does not mean your change is in the payload

`payload_sha256` moving proves something changed, not that the thing you edited
did. Three sources are passed into the payload as prebuilt files and are never
rebuilt from their sources by `rebuild.sh`:

- `notes/addon-gpu.bin` -- holds the `libexecshim/` and `bootshim/` programs
  (including `shims/watchdogd.c`'s binary) and the Metal bundle, and is passed
  through `--gpu-addon`. Nothing in the build compiles `shims/*.c`.
- `notes/stallion-gpu.trustcache` -- and an unsigned or unlisted binary in the
  addon will not run, so changing one means appending its new cdhash with
  `UniXNU/scripts/trust-append-module.py`.
- `$OUT/data-seed-role.img` -- the Data ramdisk.

When changing any of them, check `gpu_addon_sha256`, `trust_cache_sha256` and
`data_ramdisk_sha256` in `payload.json`, not only `payload_sha256`. An edit to
a shim cost four boots because the payload digest moved for unrelated reasons
each time and looked like proof.

