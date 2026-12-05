# Native converter design contract

This is the planned native surface, owned by `D10 T03`; it does not describe an implemented application. The converter is a Windows x64 desktop application built on `rizonesoft/ImpossibleSDK` and Impossible UI (operator decision 2026-12-06, updating the 2026-11-11 Resolute-SDK choice while keeping the same tool-window UI layout): portable C on llvm-mingw with CMake and Ninja, software-rendered Windows 11 controls (`im_` prefix, `im_theme`, `im_palette`, `im_host_*`) driven by WinUI 3 MIT values and checked against Impossible SDK's published Win32 import tiers (`abi/tiers.json`). Impossible SDK's design and control contracts are the governing foundation for rendering, theme tokens (`IM_DARK`, `IM_LIGHT`, `IM_CONTRAST`), typography, spacing, motion, window chrome, accessibility and tone; this document defines the tool-window layout and what is specific to an image converter. A converter surface never draws a control Impossible UI provides and never hardcodes a colour, font size or spacing value. User-supplied SVG is not an image decoder or executable input.

This file is the contract for a 1:1 implementation: every region, dimension, token, glyph and string the converter owns is stated here, and an implementation matches it within the tolerance in [Fidelity](#fidelity). [`converter-reference.html`](converter-reference.html) in this folder draws the same screens as a visual reference; where the drawing and this file disagree, this file wins and the drawing is corrected. SDK facts were read from `rizonesoft/ImpossibleSDK` at `1bf93e22` (2026-12-02); `D10 T03 §1` re-reads them at the commit it pins and corrects this file in the same commit if they moved.

## Decisions

- **UI SDK (operator, 2026-12-06).** Switched the planned converter interface from `rizonesoft/Resolute-SDK` (`resolute-ui`, C++23, Direct2D) to `rizonesoft/ImpossibleSDK` (Impossible UI, portable C, software-rendered Windows 11 controls, `abi/tiers.json` import check) before any UI code was written, keeping the exact same tool-window UI layout below. Reversal cost: re-authoring this file and `D10 T03` for another toolkit; nothing in `D10 T03` is built yet.
- **Layout (operator, 2026-11-22).** Chosen from three mockups (a queue, a single-image workbench and a codec scoreboard): the tool window with the queue as the first section and the scoreboard as Compare. Reversal cost: re-authoring this file and the shell, flow, comparison and sample items of `D10 T03`; nothing is built yet.
- **Application icon (operator, 2026-11-22).** The converter keeps RasterFold's own mark, `assets/brand/icon.svg` (the folded pixel on its rounded navy tile), in the caption, taskbar and `.ico`. Reversal cost: none for the converter; the mark is shared with the codec and the site.

## Window

| Element | Owner | Value at 100% |
| ------- | ----- | ------------- |
| Default client size | converter | 1280 x 800 DIP, centred on the primary monitor on first run; afterwards remembered per monitor |
| Minimum client size | converter | 720 x 480 DIP |
| Caption | Impossible UI | 32 DIP tall; RasterFold mark 16 x 16 DIP at `SpacingMD` from the left edge, vertically centred; title "RasterFold Converter" in Body 13 Regular, `text`, `SpacingSM` after the mark |
| Caption buttons | Impossible UI | Minimize, maximize and close, each 46 x 32 DIP with a 10 DIP glyph (the Windows 11 metrics); hover fills `surfaceHover`, close hover uses the system close red with white glyph; snap layout flyout on maximize hover |
| Backdrop and corners | Impossible UI | Impossible UI material/backdrop and rounded Windows 11 corners |
| Taskbar | converter | Progress across all running jobs of the active section; nothing decorative |

The caption, sidebar, list and status bar use Impossible UI controls wherever the pinned SDK provides them; any control Impossible UI does not yet provide is built once under `converter/app/controls/` on Impossible UI's drawing, theme and host primitives and listed in `docs/converter-building.md` as an upstream candidate for `rizonesoft/ImpossibleSDK`.

## Geometry

Values are device-independent pixels (DIP) at 100% and scale with Impossible SDK's per-monitor DPI helpers. Converter-owned values live in one header, `converter/app/layout.h`, as named constants built from the spacing tokens (`SpacingXS` 4, `SpacingSM` 8, `SpacingMD` 12, `SpacingLG` 16, `SpacingXL` 24, then 32, 40, 48). Rows marked Impossible UI record the SDK's own constant for the fidelity check; the converter never overrides them.

| Region | Owner | Normal density | Compact density |
| ------ | ----- | -------------- | --------------- |
| Sidebar width (expanded) | Impossible UI | 200 | 200 |
| Sidebar item height | Impossible UI | 40 | 40 |
| Sidebar collapse | Impossible UI | to icons below 600 DIP window width | same |
| Content header height | converter | 56 | 48 |
| Content header padding | converter | `SpacingLG` left and right | `SpacingMD` |
| Content header title | converter | Subtitle 16 SemiBold, `text`, truncates with ellipsis and tooltip | same |
| Header button | converter control | 32 tall, `SpacingMD` horizontal padding, 16 DIP glyph then `SpacingSM` then label in Body 13; gap `SpacingSM` between buttons | 28 tall |
| Primary button | converter control | as header button, fill `accent`, label and glyph `background`, SemiBold; always the rightmost header action | same |
| List header height | Impossible UI | 32 | 32 |
| List row height | Impossible UI | 28 | 24 (or 28 until compact row lands) |
| List cell padding | Impossible UI | 8 | 8 |
| Detail panel width | converter | 280, `SpacingLG` padding, `SpacingMD` between fields | 256, `SpacingMD` padding, `SpacingSM` between fields |
| Detail panel preview | converter | full panel width minus padding, 160 tall, image fitted, neutral ground | 128 tall |
| Field label | converter | Caption 11 Regular, `textSecondary`, `SpacingXS` above its control | same |
| Field control | converter control | 32 tall, 1 DIP `border`, radius 4, Body 13 | 28 tall |
| Comparison toolbar | converter | 40 tall, `SpacingMD` padding, items `SpacingSM` apart | 36 |
| Codec list visible rows | converter | up to 6 rows, then it scrolls; the comparison pane takes the rest | up to 5 |
| Comparison pane minimum | converter | 240 tall | 200 |
| Pane label | converter | Caption 11 SemiBold on `scrim`, `SpacingSM` inset from the pane corner, white text | same |
| Wipe handle | converter control | 2 DIP line in `accent`; 24 x 24 DIP grab target centred on it with the position in Caption 11 | same |
| Status bar height | Impossible UI | 26 | 26 |
| Focus ring | all controls | 2 DIP `accent`, 1 DIP offset | same |

Every hit target is at least 24 x 24 DIP. Below 960 DIP of content width the detail panel moves under the list at full width and its preview keeps its height; below 600 DIP of window width the sidebar collapses (library behaviour) and the comparison pane switches from side by side to wipe, keeping the common zoom centre.

## Sections

The sidebar lists Images, Compare and Samples, then the framework's Activity, Settings and About, with those names and in that order. Images opens selected. Each section is one content header and one body; nothing is drawn above the content header or below the status bar.

### Images

The first section: the images the tool acts on, one row each.

- **Header:** title "Images"; actions Add images, Add folder, then the primary action. The primary reads "Convert N" (N = rows in Ready) and is disabled with the tooltip "Add images to convert" when N is 0; while any job runs it reads "Cancel" and cancels every running job of the section.
- **List:** virtualized Details list control (Impossible UI or `converter/app/controls/`), multi-select, sortable by every column. Columns, left to right:

| Column | Width | Alignment | Content |
| ------ | ----: | --------- | ------- |
| Name | fills, minimum 200 | left | file name; full path in the tooltip and the UI Automation help text |
| Size | 96 | right | source file size, tabular figures, `MB` or `KB` with one decimal |
| Dimensions | 112 | right | width x height in pixels |
| Output | 96 | left | the target format's short name (FOLD, PNG, WebP, JPEG XL, TIFF) |
| Result | 112 | right | output size when finished; "N%" progress while encoding; empty otherwise |
| State | 144 | left | the state glyph (16 DIP) then the state word, from [Row states](#row-states) |

- **Detail panel:** on the right, for the selected row (or the first selected of several). Top to bottom: preview, then the fields Output format (drop-down of formats the capability registry allows for this source; a disabled entry states why), Effort (drop-down: Fast, Balanced, Thorough), Threads (drop-down: Automatic, then 1 to the logical processor count), Destination (drop-down: Beside the original, Choose folder...), and a line of facts in Caption 11 `textSecondary`: source format, bit depth, alpha, colour profile. With several rows selected, a field whose values differ shows "Mixed" and a change applies to all selected rows. With nothing selected the panel shows "Select an image to see its settings" in Body 13 `textSecondary`, centred.
- **Row actions:** context menu and keyboard: Convert (Enter), Cancel, Retry, Compare (opens the row's source in Compare), Show in folder, Remove from list (Delete). Remove never deletes a file.
- **Drop:** files or folders dropped anywhere on the section add rows; a dragged-over section shows a 2 DIP `accent` inset outline and "Drop to add images" centred in Subtitle 16.

### Row states

Each state is a glyph and a word, never colour alone. Glyph colour comes from the token named; the word is `text`.

| State | Word | Glyph | Glyph token | Announced |
| ----- | ---- | ----- | ----------- | --------- |
| ready | Ready | `circle` | `textSecondary` | no |
| importing | Importing | `loader-2`, rotating | `info` | "Importing name" |
| encoding | Encoding | `loader-2`, rotating | `info` | at start and on finish |
| verifying | Verifying | `loader-2`, rotating | `info` | at start |
| completed | Verified | `check-circle` | `success` | "name verified, N MB, saved M%" |
| completed, larger | Verified, larger | `alert-triangle` | `warning` | "name verified, output N% larger than the source" |
| cancelled | Cancelled | `circle-slash` | `textSecondary` | "name cancelled" |
| unsupported | Unsupported | `ban` | `warning` | with the reason |
| permission-denied | No access | `lock` | `error` | with the path and the operation |
| out-of-memory | Out of memory | `memory-stick` | `error` | with the budget that was exceeded |
| failed | Failed | `x-circle` | `error` | with the failing operation |

Rotation stops under reduced motion; the glyph stays still and the word carries the state. The status bar and the row tooltip carry the full reason for every error state, and Retry is offered on each.

### Compare

One source encoded by every bundled codec under the same preservation policy.

- **Header:** title is the source file name; actions Open, Run again, then the primary "Save selected" (disabled until a verified row is selected).
- **Codec list:** Details list control, single select, one row per bundled codec that accepts the source. Default sort is output size ascending; an unverified, failed or unsupported result sorts after every verified one whatever the sort column, so it can never rank as successful. Columns:

| Column | Width | Alignment | Content |
| ------ | ----: | --------- | ------- |
| Codec | fills, minimum 160 | left | codec name and mode ("JPEG XL lossless") |
| Output | 112 | right | output size |
| Relative size | 160 | left | a bar 6 DIP tall, radius 3, track `surfaceActive`, fill `textSecondary` (`accent` on the selected row), length proportional to output over source size, then the percentage in Caption 11 |
| Time | 80 | right | encode wall time, one decimal, seconds |
| Threads | 72 | right | threads the scheduler admitted |
| Exactness | 144 | left | glyph and word from [Row states](#row-states) |

- **Comparison toolbar:** a segmented control Side by side, Wipe, Difference; then Fit, Actual pixels, Zoom out, Zoom in, Reset view (glyph and label each); and in Wipe a numeric position field (0 to 100, percent). Right-aligned: a background choice for transparent images (Checkerboard, Black, White) that never alters encoded samples.
- **Comparison pane:** the original against the selected codec's freshly decoded result, on a neutral ground (`surfaceBase`) so interface colour never biases the comparison. Labels "Original" and the codec name stay visible on their panes. Rules in [Comparison](#comparison).

### Samples

- **Header:** title "Samples"; primary action "Try sample", which opens the selected sample in Compare through the real import, encode and verify flow, with no precomputed figures.
- **List:** Details list control, columns Name (fills), Kind (128: Photograph, Text, Graphics, Transparency, High depth), Dimensions (112, right), Licence (128). Provenance in the row tooltip.

### Activity, Settings and About

The framework's pages, hosted unchanged. Activity is fed by the engine's job reports, newest first, one line per finished, cancelled or refused job with its time. Settings adds one converter page with exactly these options: Theme (Follow system, Light, Dark), Density (Normal, Compact), Default output format, Default effort, Memory budget, Default destination, and Reset converter settings.

## Status bar

Left segment, in words, from the active section:

| Section | Text |
| ------- | ---- |
| Images, idle | "N images · V verified · R ready" (counts that are zero are left out) |
| Images, running | "Converting K of N · name, stage" |
| Compare | "C codecs on one source · E exact · effort E · T threads" |
| Samples | "N licensed samples" |

The right segment shows the selected item's destination path in Cascadia Mono, truncated in the middle with the full path in the tooltip. The status bar's notification toast announces job completion and errors through `UiaRaiseNotificationEvent`.

## States

Implement empty, importing, ready, encoding, verifying, completed, cancelled, unsupported, permission-denied, out-of-memory and failed states. Empty (no rows in Images) shows, centred in the list area, the `images` glyph at 48 DIP in `textSecondary`, "Add images to convert" in Subtitle 16, "Drop files or folders here, or try a bundled sample." in Body 13 `textSecondary`, and the buttons Add images and Try sample. Busy states report the current stage with accessible announcements. Errors preserve the source and settings, identify the failing operation and offer a relevant retry. A stale preview never appears under a new job's result. Results identify codec, exactness verification, elapsed work, output size, savings or growth, and destination.

## Comparison

Side-by-side views share zoom and pan in image coordinates. Offer fit, actual pixels and reset. The wipe has keyboard controls (Left and Right move 1%, Shift moves 10%, Home and End) and a numeric position exposed as a UI Automation range value; difference mode has a visible scale and a text summary of changed samples ("0 of 72,000,000 samples differ"). Background transparency choices never alter encoded pixels. Distinguish original image size from encoder input size and output size, and distinguish preview color conversion from lossless verification. Disabled output formats explain the unsupported depth, alpha, animation or metadata requirement.

## Strings

Every user-facing string resolves from the language pack (`converter/app/strings.c`); the English values are the ones in this file, quoted exactly. Labels are sentence case ("Add images", "Save selected"). Labels survive 40% localization expansion without clipping an action: a header that cannot fit moves its secondary actions into the overflow menu, never the primary.

## Icons

Interface glyphs are vector paths (Lucide SVG paths compiled or rasterized through Impossible UI's `path.h`/`draw.h`), coloured from theme tokens, with sources recorded in `converter/vendor/lucide/icons/SOURCES.md`, never drawn as ad-hoc bitmaps per size. No webview or icon font.

| Use | Glyph | In the set at `bddf5860` |
| --- | ----- | ------------------------ |
| Images (sidebar), empty state | `images` | add |
| Compare (sidebar) | `columns-2` | add |
| Samples (sidebar) | `library` | add |
| Activity (sidebar) | `activity` | add |
| Settings (sidebar) | `settings` | yes |
| About (sidebar) | `badge-info` | yes |
| Add images | `image-plus` | add |
| Add folder | `folder-plus` | add |
| Convert | `play` | add |
| Cancel | `square` | add |
| Retry, Run again | `refresh` | yes |
| Open | `folder-open` | yes |
| Save selected | `save` | yes |
| Show in folder | `folder-closed` | yes |
| Remove from list | `trash` | yes |
| Fit | `maximize` | add |
| Actual pixels | `scan` | add |
| Zoom in, Zoom out | `zoom-in`, `zoom-out` | add |
| Reset view | `rotate-ccw` | add |
| Side by side, Wipe, Difference | `columns-2`, `square-split-horizontal`, `diff` | add |
| Row states | `circle`, `loader-2`, `check-circle`, `alert-triangle` | yes |
| Row states | `circle-slash`, `ban`, `lock`, `memory-stick`, `x-circle` | add |

The application icon is RasterFold's own (see [Decisions](#decisions)). Captures at every theme and scale are test evidence, not the authoritative assets.

## Visual rules

Follow Impossible SDK's Windows 11 visual contract: follow-system theme with explicit light and dark (`IM_DARK`, `IM_LIGHT`), Windows high contrast honoured (`IM_CONTRAST`, system colours win over the palette), the accent read from the system (`ui/accent.h`), token-only colour, per-monitor DPI v2 with layout in scalable units from 100% upward, a 2px accent focus ring, logical tab order (sidebar, content header left to right, list, detail panel or comparison toolbar, pane, status bar), reduced-motion behaviour, and labels that survive localization expansion. Motion uses Impossible UI's shared animation clock (`ui/animate.h`, `ui/transition.h`): selection moves over 150ms, hover over 120ms, the theme crossfades over 300ms, and reduced motion stops all of it. Normal and compact density use the same tokens. Use neutral image backgrounds so application colours do not bias visual comparisons. Every custom-drawn control exposes UI Automation names, roles, values, focus and actions, and status changes are announced; a canvas with no accessibility tree fails acceptance.

## Fidelity

An implementation matches this file when:

1. **Tokens are exact.** Every colour, type style and spacing value in converter code is a named token or a `layout.h` constant built from one; `tests/converter/test_ui.c` fails on a literal.
2. **Geometry is within 1 DIP.** The test driver reads each region's UI Automation bounding rectangle at 100%, 150% and 200%, divides by the scale, and compares it with the [Geometry](#geometry) table and the column widths above, parsed from this file; a difference over 1 DIP fails.
3. **Strings and glyphs are exact.** Labels, state words and glyph names match this file in the English pack.
4. **Captures are recorded.** Each section and state is captured in light, dark and high contrast at both densities and at 100%, 150% and 200%, under `build/converter/captures/`, and quoted in `docs/converter-validation.md` beside [`converter-reference.html`](converter-reference.html). Captures are evidence for review, not a pixel gate; the measured checks above are the gate.

## Delivery evidence

Drive each state on Windows x64. Record keyboard-only and screen-reader runs, resize/scaling screenshots, cancellation and no-overwrite checks, decoded comparisons and dependency/import audits from clean target installations. No fixture or cross-build is described as a driven native UI test.
