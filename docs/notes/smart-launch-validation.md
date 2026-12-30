# Smart Launch: Windows validation

These are local boot observations, not compatibility ratings. The boot worker uses a
temporary working directory. It checks for both a swapchain presentation and a guest
video flip. A pass does not establish that a game reaches its menu or is playable.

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
- Earlier builds reported memory pressure around 1.2 GB used out of a 7.5 GB budget.
  Image allocation now uses the largest device-local budget with a reserve of
  `min(budget/8, 1 GiB)` and a host preference retry on device allocation failure.
  No premature pressure messages appeared in the three 70-second checks.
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
