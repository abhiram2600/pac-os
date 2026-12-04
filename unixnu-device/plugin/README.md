# The Metal plugin

Phase P0 of [the renderer plan](../../notes/GPU-PHASE-PLAN.md): find out
whether Metal will load a plugin of this board's own.

## What Metal wants

An accelerator in the registry publishes two properties, and this board's
does:

    MetalPluginName        NativeMaliMetal
    MetalPluginClassName   PacPrincipalDevice

Metal loads `/System/Library/Extensions/<MetalPluginName>.bundle` as an
ordinary bundle and instantiates its principal class, which then is the
MTLDevice. Apple's own, read off a Mac: `AGXMetal13_3.bundle`, principal
class `AGXPrincipalDevice`, an eighteen megabyte dylib inside.

## Where macOS actually looks

Not where the iPadOS path looks. The kernel's own comment in `kern_exec.c`
says it exactly:

> macOS: `+[IOGPUMetalDevice registerAcceleratorService:]` loads
> `<MetalPluginName>.bundle` from the first of `/Library/GPUBundles` and
> `/System/Library/Extensions` that libsystem_sandbox's
> `gpu_bundle_find_trusted` accepts: `rootless_check_trusted_class(bundle,
> "KernelExtensionManagement")` passes when System Integrity Protection is
> off, when the bundle is on the authenticated root volume, or when its
> rootless protection lets only that storage class write it.

`/Library` is on the Data volume and writable, which is why the macOS path
needs no union mount over a sealed directory at all -- and why the addon
installer has a case of its own: entries under the `GPUBundles/` prefix are
written to `/Library/GPUBundles`. That is where this board's bundle goes.
Integrity protection is off here (`csr-active-config=0x7f` and
`/chosen/asmb/lp-sip0`), so the trust check passes on its first clause and
the rootless protection kmutil would leave is not needed.

## How it gets onto a sealed volume (the iPadOS path, not this one)

`/System/Library/Extensions` is read-only here. XNU's own arch patch series
carries `zzy-native-gpu-addon-mount`, which with `gpu-addon=1` union-mounts
`/private/var/ngpu/addons` over that directory after the Data mount and
before launchd. The payload's `--gpu-addon` file is what the kernel writes
into `/private/var/ngpu`, so the bundle travels there as
`addons/NativeMaliMetal.bundle/*`, beside the libexec shims this board
already delivers that way. Its code still has to pass AMFI, so the dylib's
CDHash is appended to the trust bundle (`notes/stallion-metal.trustcache`).

## What this one does

Nothing but be visible. On load its principal class opens every
`IOAccelerator` it can find, and this board's accelerator logs who opened it.
That log line is the whole of P0: it says Metal found the accelerator, read
the plugin name, mounted bundle and all, loaded the code and ran it.

Build:

    xcrun clang -target arm64e-apple-macos15.0 -dynamiclib -fobjc-arc \
        -framework Foundation -framework IOKit -o NativeMaliMetal PacMetal.m
    codesign --force --sign - --identifier com.apple.NativeMaliMetal NativeMaliMetal
