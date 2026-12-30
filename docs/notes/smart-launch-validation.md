# Smart Launch: Windows validation

These are local boot observations, not compatibility ratings. The boot worker uses a
temporary working directory. It checks for both a swapchain presentation and a guest
video flip. A pass does not establish that a game reaches its menu or is playable.

## Preflight and integration

- Checked the 59 portable library entries by absolute path and title using UTF-8.
  All passed after aligning executable detection with both SELF signatures accepted
  by the loader. Six titles had previously been incorrectly rejected. The check
  reads the header and metadata; it does not validate entire dumps.
- Both adapters passed the device checks including depth, texture and storage
  formats, anisotropy, 64-bit integer shaders, vertex stores and dual-source blending.
- The local EmuHub Desktop 0.1.4 preview loaded seven isolated titles. **Check**
  passed for A Plague Tale. **Play** opened the emulator fullscreen at 1920×1080
  and displayed live guest frame status with Play disabled during execution.
  The test used a disposable profile. Explorer opened the selected primary
  save directory, and the pre-launch snapshot contained the original test data.

## RX 580, Vulkan 1.3.260

`tools/boot_matrix.py <hub> PPSA02388 PPSA02325 PPSA05682 --gpu 1 --seconds 70 --shader-validation`

- Hot Wheels Unleashed and Tropico 6 submitted frames and reached the time limit
  without an observed crash. Initial 20-second runs only reached a host presentation.
- A Plague Tale: Innocence submitted frames but exited with code 321. The failure
  reproduced with and without shader validation. The vertex/pixel pair was
  `09A622C95441AA85` / `499478B519F3B1B4` with color format 37 and depth/stencil
  format 130. The driver returned `VK_ERROR_UNKNOWN` (-13) for the original pipeline,
  the cold unoptimized retry and the depthless diagnostic. This rules out a simple
  pipeline-cache reset or depth-only workaround for this case.
- The same vertex stage compiled with pixel stage `5F4D225BBBD33B1A`. The rejected
  pixel stage uses fragment barycentrics, subgroup ballot/vote and 64-bit integers.
  Changing only the barycentric access from scalar to vector produced the same
  failure and was reverted. No SPIR-V validation error preceded the rejection.
  The cause remains unresolved. A reduced pipeline reproducer is needed to separate
  shader semantics, interface compatibility and driver compilation.
- Direct title launch reproduced this failure at 32.4 seconds with a verified
  pre-launch backup and a guest flip. The emitted vertex outputs and rejected
  fragment inputs at locations 0 and 1 both use four 32-bit floats. That rules
  out a width/type mismatch at those two locations. The successful comparison
  fragment stage reads location 1 only. Additional inputs on the failed stage
  include FragCoord, BaryCoordKHR, SubgroupLocalInvocationId and HelperInvocation.
  Neither the locations nor the extra inputs alone identify the cause.
- Earlier builds reported memory pressure around 1.2 GB used out of a 7.5 GB budget.
  Image allocation now uses the largest device-local budget with a reserve of
  `min(budget/8, 1 GiB)` and a host preference retry on device allocation failure.
  No premature pressure messages appeared in the three 70-second checks.
- Repeating the 70-second checks for Hot Wheels and Tropico returned
  `previous: "presented"`, `outcome: "presented"` and `regression: false` for both.
- Historical GTA VI logs show a depth-only pipeline with D16 (124) failing, then
  continuing without depth. This may lose depth writes. The new retry preserves the
  original attachments first. This is not evidence that the depth issue is fixed.

## GTX 970, Vulkan 1.4.312

`tools/boot_matrix.py <hub> PPSA02388 --gpu 0 --seconds 75 --shader-validation`

The driver reported `ErrorDeviceLost` during queue submission after guest frames.
The card lacks fragment barycentrics. That limitation alone does not establish
the cause of device loss. Both adapters pass the basic Vulkan device feature checks.

## Reproduction and evidence

Use `capabilities` before copying GPU indices to another machine. Per-test JSON
records are under `_BootTests/history.jsonl`; the `log` field identifies the full
output. For control comparisons keep driver, game version and launch options fixed.
The matrix does not modify manual compatibility ratings. Keep private game data,
disassembly, paths, runtime logs and saves out of public issue attachments.
