# Wave 19A patch audit

The source is `carafe/runtime/patches/autorun` for the Autorun pin in
[`revision.txt`](revision.txt). This inventory counts 28 patches that touch
`dlls/win32u/` and 38 that touch compiled frontend sources in
`dlls/ntdll/unix/`. The latter count excludes the displaced Horizon server
(`horizon.c` and its `horizon_*.h` implementation fragments). `0136` and
`0137` each occur twice in the source series. Only the sync and Vulkan
patches with those numbers are in the frontend count.

| Source area | Ported | Already covered | Excluded | Partial | Deferred |
| --- | ---: | ---: | ---: | ---: | ---: |
| win32u | 26 | 2 | 0 | 0 | 0 |
| ntdll/unix | 10 | 22 | 4 | 1 | 1 |
| Total | 36 | 24 | 4 | 1 | 1 |

## win32u

| Source patch | Disposition | Runtime patch or existing implementation |
| --- | --- | --- |
| 0009 | Ported | 0036, 0063. Reserve VI by guest window without taking it from the compositor. |
| 0010 | Ported | 0037, 0063. Take VI before creating the first native swapchain, with rollback on failure. |
| 0011 | Ported | 0038. Keep the initial OpenGL keyboard frame. It does not publish guest content. |
| 0012 | Ported | 0039. Flush accumulated mouse motion at the end of event processing. |
| 0014 | Ported | 0040. Clear the OpenGL backbuffer after the overlay has been drawn. |
| 0015 | Ported | 0041. Match the virtual mode to a game window. |
| 0016 | Ported | 0042. Place the OpenGL blit at the window's output position. |
| 0017 | Ported | 0043. Select and fit the game window. |
| 0042 | Ported | 0044, 0063. Blend the current floating keyboard into the Vulkan frame, retaining the opaque fallback when the native image cannot be blended. |
| 0043 | Ported | 0045, 0063. Blend the current floating keyboard into the OpenGL frame, retaining the blit fallback. |
| 0088 | Ported | 0047, 0063. Report shown top-level dialogs to the startup overlay. |
| 0094 | Ported | 0048. Repaint the fitted window. |
| 0097 | Ported | 0050. Refit on the owning thread and outside message-reply waits. |
| 0098 | Ported | 0051. Track synchronous message-reply waits. This is used by 0097, not telemetry. |
| 0100 | Ported | 0052, 0063 and windowing. Clip the physical pointer to the active raw display rectangle. |
| 0107 | Ported | 0053, 0063 and graphics. Wine gates and destroys its own swapchains on displacement, with present-wait protection. Graphics tracks VI ownership without destroying the Wine objects a second time. |
| 0108 | Ported | 0054, 0063. Detect a visible nonblack client flush from a guest draw and publish it after copying the pixels. |
| 0111 | Ported | 0055. Place a scaled fullscreen surface inside the bars. |
| 0112 | Ported | 0056. Mark DIB surface drawing. |
| 0113 | Ported | 0057. Keep system background and frame painting out of guest picture detection. |
| 0114 | Ported | 0058. Propagate guest draw state through scaling. |
| 0116 | Ported | 0063. Publish the dialog on its thread's input wait so it can be seen before the game paints. A real GDI, GL or Vulkan picture can dismiss loading without this wait. |
| 0137 | Ported | 0059, 0063, 0064. Acknowledge the primary picture after scaled image submission or successful direct presentation. |
| 0162 | Covered | 0027 scopes builtin winprocs and class atoms to the active guest PEB. |
| 0163 | Covered | 0027 and frontend child cleanup free the per-guest class state. |
| 0165 | Ported | 0062. Do not call an unavailable builtin winproc. |
| 0180 | Ported | 0060. Repaint the hierarchy synchronously after a successful refit. |
| 0186 | Ported | 0061. Leave a framed window already covering the screen in place. |

The OpenGL and Vulkan renderers use the runtime floating keyboard. The
legacy launcher is not included. The runtime owns the loading, settings, and error screens. Native display
reservation, GL acquisition, and swapchain creation do not count as a
guest picture. GDI draws, successful GL swaps, and acknowledged Vulkan
submissions drive startup dismissal.

## ntdll/unix

| Source patch | Disposition | Runtime patch, existing implementation or dependency |
| --- | --- | --- |
| 0004 | Excluded | Legacy alert-wait diagnostics. |
| 0006 | Covered | 0006 is already in this series. |
| 0022 | Covered | 0003 sends all requests, including `get_handle_fd`, directly through the in-process transport. |
| 0026 | Covered | Runtime child teardown uses the existing frontend reaper. The legacy runtime's thread-budget caller of `horizon_join_ended_thread` is absent. |
| 0033 | Ported | 0072 takes the runtime checkpoint on syscall entry and return for bound threads. 0073 transfers i386 registers using the stopped target's CPU area. |
| 0034 | Ported | 0072 sends bound delays through the runtime wait engine. A suspend wakes the delay into its checkpoint and resume uses the original deadline. Termination wakes the delay and uses the requested exit code. |
| 0037 | Excluded | Reports into the omitted launcher error-relaunch flow. |
| 0078 | Ported | 0046. Opt-in 2 MiB view placement with fallback to standard granularity. |
| 0087 | Ported | A remote context operation waits for the target to acknowledge suspension, then transfers registers while resume and exit are excluded. FEX's in-JIT interrupt path still needs a checkpoint before its pause loop. |
| 0089 | Excluded | Legacy exception telemetry. |
| 0091 | Excluded | Legacy missing-Unix-call telemetry. |
| 0095 | Ported | 0049 plus the libnx locale adapter. The system code page follows the console locale while user formats stay en-US. |
| 0118 | Partial | The runtime exchanges and applies frames already published by Wine through SELECT. Full ARM64EC syscall and Unix-dispatch caller-frame capture is not imported. |
| 0120 | Ported | Wine's converters encode and decode i386 context records in 0073. SELECT reuses Wine's existing converters for stopped-context replies. |
| 0126 | Ported | Wine PE 0003 supplies the fixed-width descriptor. Wine Unix 0071 publishes and clears it around the real alert wait. The runtime can interrupt that wait on an accepted termination request. |
| 0127 | Ported | Managed worker and child exit paths unlink a pending PE wait under the guest queue lock before their native thread exits and the reaper releases its stack. |
| 0129 | Covered | 0019 already imports the original immediate-read completion fix. |
| 0136 | Ported | 0064 connects the successful event signal to the process-owned picture notification. |
| 0140 | Ported | The runtime filesystem matches long and short names and DOS wildcards. Patch 0070 only connects the returned name to Wine's private short-name formatter. |
| 0141 | Covered | 0033 requires a valid inode for object IDs. |
| 0144 | Covered | 0005 and frontend launch hand off children without a Unix process. |
| 0145 | Covered | 0010 owns guest views and address limits. |
| 0148 | Covered | 0013 prepares the guest ntdll and its dispatchers. |
| 0149 | Covered | 0015 and the frontend enter children using active guest state. |
| 0150 | Covered | 0012 binds guest stack and thread state, and 0022 attaches workers before server init. |
| 0151 | Covered | 0017 reports the active guest machine. |
| 0157 | Covered | 0016 and 0020 bootstrap the shared native WoW64 loader. 0031 exposes the loaded CPU module. |
| 0158 | Covered | 0014 uses the active guest machine in ARM64 signal selection. |
| 0159 | Covered | 0010 and 0026 supply active guest limits and view mappings. |
| 0166 | Covered | 0013 resolves the child exception dispatcher. |
| 0167 | Covered | 0010 and the frontend carry child-owned view and dispatcher state. |
| 0169 | Covered | 0015 dispatches ARM64EC child exceptions using the active dispatcher. |
| 0171 | Covered | 0010 unmaps the guest views at child cleanup. |
| 0173 | Covered | 0025 restricts the fd cache to the root process. |
| 0174 | Covered | 0024 protects shared views in their owning context. |
| 0190 | Covered | 0028 reports the active guest process ID. |
| 0194 | Deferred | The old patch requires the per-guest FEX code owner from Carafe's 0193. Runtime translation has exit cleanup for its own JIT registry, but this does not establish release of PE FEX code before the views go away. |
| 0196 | Covered | 0011 and 0026 map NLS sections within the active guest address limit. |

Deferred items need changes outside the Wine Unix component and this
wave's owned display, windowing, graphics and overlay paths. No fallback
symbols are installed for those dependencies.

## Wave 28D filesystem consolidation

Removed the old layered filesystem patches `0008`, `0063`, `0071`–`0074`,
and `0076` (Wave 28C numbers). The ordered lower-layer lookup, directory
metadata and enumeration, and create policy are now in
`src/modules/file_system/`, with native POSIX adaptation in the Wine bridge.
C: starts at the title's NAND save directory. Reads can fall back to SD and
then RomFS. Writes and new directories stay on the writable layer. An
existing lower-layer directory is a collision, including when its parent is
absent from the writable layer.

The remaining `0070` is a Wine ABI adapter, not a second resolver:

- Wine selects the logical C: prefix before any POSIX call. Routing it to
  the save namespace there keeps Windows C: distinct from a physical
  `sdmc:` path reached via Z:.
- Wine's exact probes require only existence. A POSIX `fstatat` cannot
  tell whether the caller needs real attributes. The explicit existence
  hook uses Horizon's entry-type request when available.
- Wine owns the case and DOS-alias matching loop. The directory-open
  hook gives that loop the next readable layer; the loop must observe
  `readdir` and `closedir` errors itself or Wine replaces them with
  name-not-found. The Windows enumeration protocol is still served by
  the filesystem module.
- The private directory-info formatter consumes a path and short name,
  not the filesystem module's entry structure. It receives the selected
  backing path and can reuse Wine's short-name formatter. A physical
  backing path that still exists wins, so a Z: directory entry on SD
  does not pick up a C: save override.
- FreeType opens the path itself, outside Wine's `openat` ABI. Its
  call must declare read-only lookup and get an actual readable
  backing path instead of a logical location that may exist only
  on a lower layer.
