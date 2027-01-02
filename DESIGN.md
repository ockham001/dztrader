---
name: DZTrader
description: Quant trading operations console — dense, quiet, status-first
colors:
  ink-strongest: "#0F1115"
  ink-secondary: "#43454A"
  ink-tertiary: "#61666B"
  ink-disabled: "#81858C"
  paper-base: "#FFFFFF"
  paper-secondary: "#F5F7FA"
  paper-tertiary: "#EBEEF2"
  ink-strongest-dark: "#F9FAFB"
  ink-secondary-dark: "#CFD3D8"
  ink-tertiary-dark: "#ADB2B8"
  ink-disabled-dark: "#81858C"
  paper-base-dark: "#151517"
  paper-secondary-dark: "#232324"
  paper-tertiary-dark: "#353638"
  brand-neutral: "#0F1115"
  brand-neutral-hover: "#43454A"
  brand-neutral-active: "#353638"
  brand-neutral-dark: "#F9FAFB"
  brand-neutral-hover-dark: "#EBEEF2"
  brand-neutral-active-dark: "#CFD3D6"
  invert-light: "#0F1115"
  invert-dark: "#F9FAFB"
  overlay-l1: "rgba(97, 102, 107, 0.08)"
  overlay-l2: "rgba(97, 102, 107, 0.12)"
  overlay-l1-dark: "#EBEEF20A"
  overlay-l2-dark: "#EBEEF20F"
  on-invert-light: "#FFFFFF"
  on-invert-dark: "#151517"
  surface-card-light: "#F5F7FA"
  surface-card-dark: "#232324"
  surface-panel-light: "#F9FAFB"
  surface-panel-dark: "#1B1B1C"
  rise-crimson: "#C3432E"
  rise-crimson-dark: "#ED6A53"
  fall-jade: "#048145"
  fall-jade-dark: "#4AB071"
  status-success: "#22C55E"
  status-alert: "#F59E0B"
  status-warning: "#DD8629"
  status-error: "#EC1313"
  status-error-dark: "#F25A5A"
  status-primary: "#4176E6"
  status-primary-dark: "#7AAAFF"
  focus-ring: "#0F1115"
  focus-ring-dark: "#F9FAFB"
  contract-gold: "#B8860B"
  contract-gold-dark: "#D4A017"
typography:
  display:
    fontFamily: "\"SF Pro\", \"PingFang SC\", system-ui, -apple-system, \"Segoe UI\", Roboto, sans-serif"
    fontSize: "52px"
    fontWeight: 600
    lineHeight: "60px"
    letterSpacing: "-0.03em"
  headline-md:
    fontFamily: "\"SF Pro\", \"PingFang SC\", system-ui, -apple-system, \"Segoe UI\", Roboto, sans-serif"
    fontSize: "22px"
    fontWeight: 600
    lineHeight: "32px"
    letterSpacing: "0"
  title-sm:
    fontFamily: "\"SF Pro Text\", \"PingFang SC\", system-ui, -apple-system, \"Segoe UI\", Roboto, sans-serif"
    fontSize: "17px"
    fontWeight: 600
    lineHeight: "26px"
    letterSpacing: "0"
  body-base:
    fontFamily: "\"SF Pro Text\", \"PingFang SC\", system-ui, -apple-system, \"Segoe UI\", Roboto, sans-serif"
    fontSize: "15px"
    fontWeight: 400
    lineHeight: "22px"
    letterSpacing: "-0.02em"
  body-sm:
    fontFamily: "\"SF Pro Text\", \"PingFang SC\", system-ui, -apple-system, \"Segoe UI\", Roboto, sans-serif"
    fontSize: "12px"
    fontWeight: 400
    lineHeight: "18px"
    letterSpacing: "0"
  body-xs:
    fontFamily: "\"SF Pro Text\", \"PingFang SC\", system-ui, -apple-system, \"Segoe UI\", Roboto, sans-serif"
    fontSize: "11px"
    fontWeight: 400
    lineHeight: "16px"
    letterSpacing: "0"
  label-md:
    fontFamily: "\"SF Pro Text\", \"PingFang SC\", system-ui, -apple-system, \"Segoe UI\", Roboto, sans-serif"
    fontSize: "13px"
    fontWeight: 500
    lineHeight: "20px"
    letterSpacing: "0"
  metric:
    fontFamily: "\"Inter\", \"SF Pro Text\", \"PingFang SC\", system-ui, -apple-system, \"Segoe UI\", Roboto, sans-serif"
    fontSize: "11px"
    fontWeight: 400
    lineHeight: "16px"
    letterSpacing: "0"
  code:
    fontFamily: "\"JetBrains Mono\", ui-monospace, \"SF Mono\", Menlo, Consolas, monospace"
    fontSize: "13px"
    fontWeight: 450
    lineHeight: "20px"
rounded:
  "0": "0px"
  "1": "1px"
  "2": "2px"
  "3": "3px"
  "4": "4px"
  "6": "6px"
  "8": "8px"
  "10": "10px"
  "12": "12px"
  "16": "16px"
  "20": "20px"
  "24": "24px"
  "32": "32px"
  full: "999px"
  xs: "2px"
  sm: "4px"
  md: "6px"
  lg: "8px"
  xl: "10px"
spacing:
  "0": "0px"
  "1": "1px"
  "2": "2px"
  "3": "3px"
  "4": "4px"
  "5": "5px"
  "6": "6px"
  "8": "10px"
  "10": "12px"
  "12": "14px"
  "16": "18px"
  "20": "24px"
  "24": "28px"
  "32": "36px"
  "40": "44px"
  "48": "48px"
  "64": "64px"
components:
  button-primary:
    backgroundColor: "{colors.invert-light}"
    textColor: "{colors.on-invert-light}"
    rounded: "{rounded.8}"
    padding: "0 14px"
    height: "28px"
  button-secondary:
    backgroundColor: "{colors.overlay-l1}"
    textColor: "{colors.ink-strongest}"
    rounded: "{rounded.8}"
    padding: "0 14px"
    height: "28px"
  button-brand:
    backgroundColor: "{colors.brand-neutral}"
    textColor: "{colors.paper-base}"
    rounded: "{rounded.8}"
    padding: "0 14px"
    height: "28px"
  button-danger:
    backgroundColor: "{colors.status-error}"
    textColor: "{colors.paper-base}"
    rounded: "{rounded.8}"
    padding: "0 14px"
    height: "28px"
  input:
    backgroundColor: "{colors.overlay-l1}"
    textColor: "{colors.ink-strongest}"
    rounded: "{rounded.8}"
    padding: "0 14px"
    height: "32px"
  card:
    backgroundColor: "{colors.surface-card-light}"
    textColor: "{colors.ink-strongest}"
    rounded: "{rounded.12}"
    padding: "24px"
  panel:
    backgroundColor: "{colors.surface-panel-light}"
    textColor: "{colors.ink-strongest}"
    rounded: "{rounded.12}"
  tag:
    backgroundColor: "{colors.overlay-l2}"
    textColor: "{colors.ink-secondary}"
    rounded: "{rounded.8}"
    padding: "0 10px"
    height: "22px"
---

# Design System: DZTrader

## Overview

**Creative North Star: "The Instrument Panel"**

This is a system built to be *glanced at*, not read. Every screen answers one question — is everything still running — and the visual language is engineered for that answer to arrive in under a second, at a distance, while the operator is also watching something else.

The register is deliberately generic — neutral system UI, no brand gesture, no signature flourish. This is a tool surface: it should get out of the way and be instantly familiar to anyone who has used an admin console. There is no custom typeface, no expressive color, no illustrative treatment. The design's contribution is restraint and consistency, not personality. Density is a feature here, not a compromise: the system earns trust by showing a lot at once and letting the exceptions find the eye, never by spreading three numbers across three screens.

Depth is nearly absent. Panels sit flat on the page separated by hairlines; elevation is reserved for things that float above the document (menus, dialogs, tooltips) and therefore need to be distinguishable from it. Typography carries hierarchy instead of size jumps and drop shadows: a 13px semibold and a 15px regular read as clearly different ranks when everything around them is 11–12px.

Color is spent carefully and only on state. The chrome is achromatic on purpose — including brand identity after ADR 0062 — so that the chromatic families that do appear — rise/fall, the five status hues, and file-type icons (an explicit exception for type recognition, never state) — each mean exactly one thing. When the whole interface is grey, a single amber cell is unmissable.

**Key Characteristics:**
- Neutral system UI stack; no brand typeface, no expressive chrome
- Density over breathing room; 11–15px body range, compact 32px control heights
- Neutral brand identity: contrast, not hue; the mark is single-colour (ADR 0062)
- Achromatic chrome; color reserved for state and file-type identification, never decoration
- Flat panels, hairline separation, elevation only for overlay
- Light and dark are peers, not modes — both are first-class, fully specified
- Numerals get tabular figures and monospace faces; text never does

## Colors

A near-achromatic grey spine with DSH's slight cool-grey offset. Under ADR 0062 (landed in #1372), brand identity is also achromatic — `--bg-brand` takes DSH's `brand-primary` neutral pair — so the chromatic families allowed to speak are rise/fall (direction), the five status hues (process state), and the file-type icon exception (type recognition, not state — see The Achromatic Chrome Rule). A fourth family, contract gold, exists in the token file but has no consumers — see below.

### Primary

- **Brand — neutral identity (ADR 0062 decision 1; landed in #1372):** `--bg-brand` = DSH `brand-primary`: light `#0F1115` / dark `#F9FAFB`; the foreground flips with the ground (light `#FFFFFF` / dark `#151517`). Identity is carried by contrast, not hue. The brand mark, the login submit button and the solid `admin` role badge use it; ordinary buttons, switches and tags never use it *for identity* — checkboxes, radios, sliders and switches borrow the same neutral value for their checked/on ink without carrying brand meaning (see Switches). Brand Violet (#4B3FE3) is retired: no `--brand-*` scale remains in the token files. This restriction is what keeps the identity legible as a signal rather than as wallpaper.
- **Logo (ADR 0062 decision 2; landed in #1372):** single-colour `DZ-Bolt.svg` — near-white ground with a near-black T. Geometry is unchanged (rounded square + block T); the violet gradient is removed.

### Secondary

- **Rise / Fall (ADR 0062 decision 3; landed in #1372):** Direction of change. **Red is up, green is down** — Chinese futures convention, the inverse of the Western default. This is a domain invariant, not a palette preference, and the hue is unchanged; only lightness follows the theme: light rise `#C3432E` / fall `#048145`, dark rise `#ED6A53` / fall `#4AB071` (`--color-rise` / `--color-fall`, defined in all three theme blocks). Applied to position deltas, trade side, and P&L; never to decoration.
- **Status hues** (five families) — Success, Alert, Warning, Error, Primary: Process and connection state, aligned to DSH's green / amber / red semantic-alias layer and the DeepSeek blue link family (ADR 0062 decision 1; landed in #1372). Default values (light / dark): success `#22C55E` / `#22C55E`, alert `#F59E0B` / `#F59E0B`, warning `#DD8629` / `#DD8629`, error `#EC1313` / `#F25A5A`, primary `#4176E6` / `#7AAAFF`. Each ships a three-step surface ramp (`-surface-l1/l2/l3`) for tag and badge backgrounds, plus a separate `-on-surface` text step that darkens in light mode and lightens in dark mode so the label clears 4.5:1 on top of its own tinted ground: light `#233C2C` / `#27241F` / `#27241F` / `#570C0C` / `#1D4FC4`, dark `#4ED17E` / `#F7AD31` / `#F7AD31` / `#F87171` / `#7FB0FF` (success / alert / warning / error / primary). Note the ramps are not uniform: primary and success step 12/18/36% alpha, warning and error 12/16/36%, alert 14/20/36%.
- **Contract Gold** (`#B8860B` light / `#D4A017` dark): **Unused.** The token pair `--bg-contract-main` / `--text-on-contract-main` is defined with the stated intent of a main-contract badge, but no component consumes it and no such badge exists in the codebase. Recorded here so it is not mistaken for a live semantic color.

### Neutral

Under #1372 the neutral spine takes on DSH's slight cool-grey offset (`neutral-bluish` rather than pure neutral). Three deliberate deviations from DSH are kept (ADR 0062 decision 4): (1) the light-mode text ramp shifts down one step (primary 1000 / secondary 750 / tertiary 700) so tertiary clears the 4.5:1 gate; (2) `--text-disabled` takes the `label-tertiary` step, not DSH's `label-dimmed`; (3) dark `--bg-card` takes `neutral-900`, not DSH's `card-fill` (`neutral-850`).

- **Ink Scale** — Strongest `#0F1115`, Secondary `#43454A`, Tertiary `#61666B`, Disabled `#81858C` (light) and the inverse‑weighted set `#F9FAFB` / `#CFD3D8` / `#ADB2B8` / `#81858C` (dark).
- **Paper Scale** — Base `#FFFFFF`, Secondary `#F5F7FA`, Tertiary `#EBEEF2` (light); Base `#151517`, Secondary `#232324`, Tertiary `#353638` (dark).
- **Overlay steps** — Four alpha levels (`l1` 8% → `l4` 20%) of a mid-grey, used for hover grounds, hover states, scrims, and input fills. They compose over any background, so one token works on both paper levels.

### Named Rules

**The One Job Rule.** Every chromatic family has exactly one meaning. Crimson/jade is direction, the five status hues are process state; identity is carried by contrast, not hue (ADR 0062) and never spends a family on decoration. Gold is reserved for main-contract instruments but is currently unassigned — no component consumes it. Nothing decorative is ever allowed to borrow a family — the moment amber can mean "attention" *or* "accent", the amber cell stops working. **Liveness signals** (e.g. the resource monitor's host-strip pulse dot) answer one question — *is the sender still advancing data?* — judged by data age, not by WebSocket connection state and not by metric health; they may use success (data flowing) / warning (sender stopped). This is a *different fact* from metric health even though it shares the same hue family — never interchange the two meanings (see `GLOSSARY.md`「存活信号」). `-default` 6px graphic contrast on light surfaces is a known limitation tracked in #434 (redundant signal: the same fact is always in text). File-type icons are the one further chromatic exception (see The Achromatic Chrome Rule) and still mean only what type of file it is — never status.

**The Achromatic Chrome Rule.** Backgrounds, borders, text, icons, and every ordinary control are grey. If a surface needs to feel important, it gets weight or position — not hue. **File-type icons are the one chromatic exception:** they may use hue — Material Icon Theme's coloured file icons (#1374) — to express file type identification, never status; BIN / LOG / registered text badges and all monochrome UI icons (navigation, buttons, toolbars) stay as they are. Control checked / on states (switch, checkbox, radio, slider) are neutral ink, not a hue — a switch's on state is no longer green. Apart from rise/fall, the five status hues and these file-type icons, no interface chrome carries colour.

**The Paired-Step Rule.** Every status color exists in three coordinated forms: a solid `-default` (dots, bars, icons), a transparent `-surface` (tag grounds), and a text `-on-surface` (tag labels). Use them as a set. Substituting one for another is what produced the contrast failures this system already had to repair.

## Typography

**Display Font:** SF Pro / PingFang SC (system stack)
**Body Font:** SF Pro Text / PingFang SC (system stack)
**Label/Metric Font:** Inter (numerals and counts)
**Mono Font:** JetBrains Mono (codes, IDs, prices)

**Character:** A system UI stack that disappears. There is no brand typeface and no editorial gesture — the type is Apple-native in rhythm, tight-tracked at large sizes, and completely neutral at reading sizes. The only typographic expressiveness lives in the metric and mono faces, where alignment matters more than personality.

### Hierarchy

- **Display** (600, 52px/60px, -0.03em): Defined in the scale but **unused** — no screen currently consumes it. The largest type in the running app is 48px, in the About dialog's product name.
- **Headline** (600, 22–32px, 32–40px): Login page title (26px) and page-level headings. The app shell topbar title is an exception at 12px semibold.
- **Title** (600, 14–17px/22–26px): Panel titles, card titles, dialog titles.
- **Body** (400, 15px/22px, -0.02em): Default reading size for dialogs, forms, and table cells.
- **Small body** (400, 12px/18px): Panel sub-labels, meta rows, compact tags.
- **Micro** (400, 11px/16px): Topbar chrome, timestamps, status badges, count pills.
- **Label** (500, 13px/20px): Form labels, table headers (uppercase), button text at body scale.

### Named Rules

**The Tabular Numerals Rule.** Any figure that can change — price, quantity, P&L, count, percentage — carries `font-variant-numeric: tabular-nums` and usually a mono or metric face. Text never switches faces to change weight; numbers never align to proportional widths. Without this, a row of updating prices jitters and the whole panel reads as broken.

**The No Display Type In The Shell Rule.** The 40–52px display steps are dead tokens today: nothing consumes them. The largest type actually rendered anywhere is the 48px About-dialog product name; the login title stops at 26px. Inside the app shell, treat 32px as the practical ceiling and keep the interface between 11 and 17px. Enlarging a number to make it important destroys the density the panel depends on.

## Layout

The shell is a two-column grid: a sticky 220px sidebar (collapsing to a 56px icon rail) beside a workspace column. Below 768px the sidebar leaves the flow entirely and becomes a 260px off-canvas drawer. The collapsed rail preference is persisted per user in local storage (`dztrader:sidebar-collapsed:v1:<user_id>`) and restored on reload or re-entry; mobile neither applies nor persists it. A closed mobile drawer is `inert` and `aria-hidden`, its brand-row control becomes a close-drawer button, focus moves into the drawer on open, and closing returns focus to the topbar trigger. Widths (220 / 56 / 260) and the 768px breakpoint are fixed. The topbar is a 32px sticky strip — deliberately thin, because it is permanent chrome and every pixel it takes is a pixel the panels cannot use.

Breakpoints are Tailwind-aligned and closed: `base <640`, `sm ≥640`, `md ≥768`, `lg ≥1024`, `xl ≥1280`. The width values are whitelisted and machine-enforced by a test, so a new arbitrary breakpoint is a build failure rather than a slow drift. Layout reflow lives in CSS media queries; behavioral branches (drawer versus rail) live in a `matchMedia` composable, so the two never disagree about the same width.

The dashboard is a three-zone grid — left column, a 6px drag gutter, right column — with a bottom band. Panels are resizable via injected flex coefficients; the track sizing stays in CSS so media queries can still override it without `!important`. Panel gutters are 6px; internal panel padding is drawn from {0, 1, 4, 6, 10, 14, 18}px, with region headers and footers at 10px/18px and table cells at 6px/14px. The whole point is that the full status set fits on one laptop or tablet screen without scrolling.

Spacing is scale-free by design: the token names are pixel values (`--spacer-8` is 10px, `--spacer-16` is 18px), not t-shirt sizes. This looks wrong and is intentional — the values were inherited from a design tool export and renaming them would have silently re-bound hundreds of call sites.

### Mobile Safari

- **No focus zoom.** Under `pointer: coarse` every input, select, and textarea gets a font-size of at least 16px, so iOS Safari does not zoom the page when a field receives focus. The fix is the font floor, not disabling zoom.
- **Taps mean taps.** Interactive controls carry `touch-action: manipulation`, so double-tapping a row or button does not trigger browser zoom.
- **Viewport and safe areas.** The viewport meta includes `viewport-fit=cover`; full-screen overlays, modals, and drawers use `100dvh` (with a `100vh` fallback) and pad the top and bottom with `env(safe-area-inset-*)`. Pinch zoom stays available: `maximum-scale=1` and `user-scalable=no` are forbidden.
- **390px pages fit.** At a 390px-wide viewport every page opens without page-level horizontal overflow. Wide tables scroll horizontally inside their panel or own scroll region and never widen the page.

## Elevation & Depth

Overwhelmingly flat. Panels are separated from the page by a 1px hairline and by a tonal step in the paper scale, not by shadow. A dashboard panel does carry one nearly-invisible shadow (`0 1px 3px` at 6% ink) that reads as a crisp edge more than as lift.

Shadows appear only where something genuinely floats: menus, dropdowns, popovers, dialogs, drawers, and toasts. Some of the floating-layer shadows are built with `color-mix()` against the current text color rather than hardcoded black. That reads correctly in light mode, where the ink is dark and the mix lands as a soft grey — but it does **not** produce a deep shadow in dark mode: there `--text-default` is light, so the same mix composites as a faint *glow*, not as darkening. Treat that mix as a lift hint, not as depth. Anything that has to keep a readable edge over dense, variable-brightness content (the toast) uses `--shadow-overlay` instead — a token whose light and dark values are specified separately (see Shadow Vocabulary). The three `--shadow-sm/lg/xl` utility tokens in `design-tokens.css` are still hardcoded `rgb(0 0 0 / …)` and have seven call sites outside their own definition; new floating layers should follow `--shadow-overlay` (or the `color-mix()` lift hint), not those.

Backdrop blur is used twice, both defensibly: the topbar blurs content scrolling beneath it (with a gradient fade at its lower edge so text dissolves rather than clipping), and the modal overlay blurs the page behind it.

### Shadow Vocabulary

- **Edge** (`0 1px 3px` ink @6%): Dashboard panels. Barely a shadow; provides the panel boundary.
- **Popover** (`0 12px 32px` ink @16%, `0 2px 8px` ink @8%): Dropdowns, menus, tooltips.
- **Dialog** (`0 24px 64px` ink @14%, `0 4px 16px` ink @8%): Modals and drawers.
- **Overlay** (`--shadow-overlay`; light `0 16px 40px` black @12% + `0 2px 8px` black @6%, dark 50% / 30%): Content that floats over dense, variable-brightness content and must keep a readable edge — today the toast. Two layers (a wide spread plus a tight contact shadow), because a single wide blur over a table reads as a smudge.

### Named Rules

**The Elevation-Is-A-Promise Rule.** A shadow means the thing is above the document and can be dismissed. Nothing that stays put gets one. Panels are not cards floating over a background; they are the background.

**The Shift-Not-Scale Rule.** Interactive feedback is a background-alpha change or a border-color change at 120ms. Nothing grows, lifts, or bounces on hover. In a surface watched for hours, movement is a cost.

## Shapes

Corners are soft but restrained: the workhorse radius is 8px on every control (buttons, inputs, selects, tags, nav items), 12px on every container (cards, panels, dialogs, drawers, empty states). Larger radii exist in the scale (16/20/24/32) but are essentially reserved; `--radius-full` is for dots, pills, and the count badges on tabs.

Borders are 1px and almost always `--border-neutral-l1` — a 12% grey that is visible on paper-secondary but nearly invisible on paper-base. Focused inputs thicken to 2px and shift to `--border-neutral-l3` (36%), which is the system's one border-weight change.

The `1px → 2px` focus and the 8/12 pairing are the entire form language. There is no clipping, no cut corners, no asymmetric geometry, no decorative border.

### Focus Rings

Keyboard focus is drawn by exactly **one** rule, in `layout.css`:

```
:focus-visible {
  outline: var(--border-width-focus) solid var(--border-focus);
  outline-offset: var(--spacer-2);
}
```

- **`:focus-visible`, never `:focus`.** `:focus-visible` is what keeps mouse clicks on buttons and links from drawing a ring (measured: after clicking any button, `outline-style` stays `none`). `:focus` remains free for *non-ring* feedback — a field's border stepping to a darker border token — which is exactly the difference the two pseudo-classes are for. Note that text inputs, textareas and selects match `:focus-visible` even on a mouse click: the spec defines it that way because a clicked text field always needs its caret visible, and the UA draws a ring there too on a page with no author styles. Clicking into a field showing its ring is baseline browser behaviour, not a regression.
- **2px solid ink, not a tinted border.** `--border-focus` is the ink-strongest colour (`#0F1115` light / `#F9FAFB` dark), not a border token: the 12%/18% greys used for hairlines score 1.16–1.57:1 against paper, far below the 3:1 WCAG 1.4.11 asks of non-text indicators. The ring is held to the text minimum (4.5:1) instead, and is contrast-tested in `tokenContrast.spec.ts` (`focus-ring-on-*`).
- **`outline`, not `box-shadow` or `border`.** Outline takes no space in the box model, so drawing it cannot move layout, and it follows the element's radius (Chrome 94+).
- **`outline-offset: 2px` — the ring sits *outside* the box.** The offset buys a gutter of paper between the control and its ring, so the ring reads as a ring rather than as a second border. It also decides *what the ring is seen against*: the ring's background becomes the page, which is why the 4.5:1 minimum holds everywhere. Drawing it *inside* was tried and rejected — inward, the ring lies on the control's own fill and vanishes: `.ds-btn--primary` / `.ds-btn--brand`, a checked `.ds-check__box` and the switch's on state all resolve to the same neutral value as the ring (`#0F1115` light / `#F9FAFB` dark, 1:1). That is worse than the hairline-border defect this system replaces.
- **Outward rings get clipped by `overflow` ancestors, so the clip sites are fixed, not the ring.** A full tab sweep (9 pages × light/dark, 654 focus stops) found 46 clipped stops before the fixes and 14 after — every remaining one is *inside* a scroll content area, which is scroll semantics (content scrolled out of view is not visible), not a ring defect. The two real sites: `.sidebar-nav-scroll` gets padding equal to the ring's overhang with an equal negative margin (layout-neutral, measured identical content box), and the two topbar icon buttons inset their ring because they sit 1.5px from the viewport top.
- **Two places draw their own copy, and they use the same tokens:** the self-drawn check/radio/switch controls paint the ring on their *visual box* via the adjacent-sibling selector (the real `<input>` is a 1×1 clipped proxy), and `.ds-input` paints it on its wrapper via `:has(input:focus-visible)` (with a `:focus-within` fallback behind `@supports`). Neither invents a colour.
- **Never `outline: none` without a replacement.** `dz/focus-ring` (stylelint, error) fails any rule that kills the ring unless it carries `/* dz-focus-ring-ok: <reason> */`. The only standing exemption is `.ds-input input`, whose ring lives on the wrapper one line above.
- **Inset is the exception, and it is pinned.** Four selectors invert the offset, in two kinds. (1) Two topbar icon buttons (`outline-offset: calc(-1 * var(--spacer-2))`): they sit 1.5px from the viewport top, so an outward ring's upper arc falls under the workspace's `overflow: hidden` and renders as an open `[`. Inset costs them nothing because their background is transparent, so the ring still reads against the topbar's paper ground (18.90:1 light / 17.45:1 dark). (2) Two table row selectors — the order rows in the dashboard panel (`dashboard.css`) and in the trading-data tab (`OrdersTab.vue`), both `outline-offset: -2px`: rows sit inside table/virtual-scroller `overflow: hidden` containers, so an outward ring is clipped into an open bracket. They are content rows on the table's own ground, not dark-filled controls, so the ring still reads against the page (16.24–18.90:1 light / 11.57–17.45:1 dark). In both kinds only the **offset** is redeclared — colour and width still come from the one global rule. `focusRing.spec.ts` pins the list selector by selector — adding another inset ring, for instance on a dark-filled control, fails the suite.
- **Focusable containers** that are only reachable programmatically (`<main tabindex="-1">`, modal focus traps) keep the global ring. `.app-shell__main` alone overrides `outline-offset` to `-2px` so that focusing the whole `<main>` hugs the viewport edge instead of framing the entire page; it changes only the offset — colour and width still come from the one global rule.

### Named Rules

**The 8-And-12 Rule.** Controls are 8px, containers are 12px. A control inside a container aligns its radius to the control scale, never to the container's. This one decision is why the whole interface looks like one system even though it spans a hundred components.

**The Hairline-Only Rule.** Separation is a 1px `--border-neutral-l1` rule or a tonal step — never both at once, never a heavier divider to signal emphasis. Emphasis comes from type weight and position.

## Components

### Buttons

- **Shape:** 8px radius, three fixed heights — 24px (`--sm`), 28px (`--md`, the default), 32px (`--lg`). Horizontal padding 10/14/18px by size. Never sized by content.
- **Primary:** Inverted ink — dark fill on light mode, light fill on dark mode, via `--bg-invert`. This is the confirmation action. It is token-distinct from the brand identity fill (`--bg-brand`), though after ADR 0062 both resolve to the same neutral extremes; the primary button carries no brand meaning.
- **Secondary:** Overlay-l1 ground with a hairline border; hover steps to l2.
- **Tertiary / Ghost:** Transparent until hover, then overlay-l2.
- **Brand:** Neutral identity fill — `--bg-brand` (DSH `brand-primary`: near-black light `#0F1115` / near-white dark `#F9FAFB`) with a foreground that flips with the ground (`--text-onbrand`: light `#FFFFFF` / dark `#151517`); used once per screen at most (the login submit). It carries identity, not affordance (ADR 0062; landed in #1372).
- **Danger / Danger Subtle / Warning:** Status-error and status-warning fills, or their `-surface` tint for the subtle variant.
- **Hover / Focus:** Background and border-color transitions at 120ms. No transform, no shadow growth.
- **Disabled:** Primary swaps to `--text-oninvert-disabled`, a dedicated token that exists specifically because the generic disabled grey is the same value as the disabled ground in dark mode and produced invisible text.
- **Shared implementation (landed in #1375):** Every action button is the shared `.ds-btn` atom family in `components.css`: variants `--primary` / `--secondary` / `--tertiary` (`--ghost` alias) / `--danger` / `--danger-strong` / `--danger-subtle` / `--warning` / `--brand`, sizes `--sm` / `--md` / `--lg`, icon-only `--icon` (square 24/28/32) with `--danger-icon` for transparent destructive glyphs (always combined with `--icon`), and text-link actions `.ds-link-btn` (`--status`, `--strong`). Loading uses `.ds-btn__spinner`. Every variant carries a `[disabled]` rule with `cursor: not-allowed`: primary swaps to its dedicated `--text-oninvert-disabled` on `--bg-invert-disabled`, brand keeps `--text-onbrand` on `--bg-brand-disabled`, and the remaining variants (secondary, tertiary / ghost, danger, danger-strong, danger-subtle, warning, danger-icon) degrade to neutral `--text-disabled`; each calling site keeps its reason carrier (`title` / `aria-label` / adjacent text). There is no wrapper Vue button component — the CSS atoms are the single implementation that 50+ files already consume.
- **Local hooks only:** A local class may remain as a layout / geometry hook where an existing control's geometry must not change (the 44px `FloatingWindow` title-bar buttons, 36px sidebar rows, 20px toast chrome, 38px login submit, row-action density overrides); appearance and interaction (color, hover, active, focus, disabled, cursor, transition) come from the shared classes. A local class never re-implements button chrome or its hover.
- **Touch and hover:** Button-family `:hover` rules are wrapped in `@media (hover: hover)` so hover does not stick on touch; under `@media (pointer: coarse)` the shared family carries a 44px hit area (`.ds-btn` / `.ds-btn--sm` `min-height: 44px`, `.ds-btn--icon` `min-width: 44px`, `.ds-link-btn` 44px block), the floating "N new rows" bubbles add their own coarse `min-height: 44px`, and the self-drawn monitor value buttons keep their existing coarse rule. Keyboard focus remains the single global `:focus-visible` ring, and icon-only buttons carry `aria-label`.
- **Exempt native `<button>` elements (not `.ds-btn` / `.ds-link-btn`; machine-checked by `buttonFamily.spec.ts`):** Tabs, segmented controls and the workspace tab strip — `ds-tab`, `ds-segmented__item`, `strategy-file-workspace__tab`, `strategy-file-workspace__tab-close` (the #1378 tab / segmented family: shared `Tabs.vue` / `SegmentedControl.vue` atoms plus the workspace tab-strip composite); selector triggers and calendar / time pickers — `ds-dropdown__trigger`, `ds-dropdown__item`, `ds-sync-select__trigger`, `ds-sync-select__item`, `ds-datepicker__trigger`, `ds-datepicker__nav`, `ds-datepicker__day`, `ds-timepicker__trigger`, `ds-timepicker__item`, `dashboard-pos-filter__trigger` (#1376 owns selectors); shared menu items (`role=menuitem`) — `ds-menu__item`, `user-menu__item`, `theme-dropdown__item`, `more-menu__item` (menu pattern, not button variants); non-button shared atoms — `ds-pagination__item`, `ds-sort-header`; row / cell / list / chart entries — `strategy-file-workspace__shortcut`, `strategy-file-tree__entry`, `strategy-file-tree__op`, `strategy-file-preview__log-item`, `td-account-cell`, `monitor-view__value-btn`, `monitor-view__metric`, `monitor-view__cpu-usage`, `monitor-view__shm-value`, `monitor-view__chart`, `sysmon-sparkline` (the inline row text actions `strategy-file-tree__op` retire when #1380 / #1381 replace them with the row 「⋯」 menu and conflict dialog); disclosures and composite toggles — `provider-config__row-head`, `broker-card__disclosure`, `import-wizard__step-btn`, `brand-toggle`; floating bubbles — `td-orders__bubble`, `td-trades__bubble`; topbar status badges — `topbar__resource`, `topbar__resource--svc`. Each reads as the thing it is (a tab, a picker, a menu item, a row, a disclosure, a chart or a badge) rather than as a primary / secondary / ghost / danger button; they keep their own hover wrapping where they are part of this ticket's button chrome, while other control-family tickets wrap theirs.

### Chips / Tags

- **Style:** 22px tall, 8px radius, overlay-l2 ground with a hairline border, 12px label.
- **State:** The tinted variants (`--success`, `--warning`, `--danger`, `--brand`) swap the ground to a status `-surface` ramp and the label to the matching `-on-surface` step; the `brand` variant is neutral identity (`--bg-brand-popup` / `--text-brand`), not a hue (ADR 0062). The neutral variant uses a white overlay rather than grey in both themes.

### Cards / Panels

- **Corner Style:** 12px.
- **Background:** `--bg-base-secondary` for cards; dashboard panels use `--bg-card`, which differs from it (light panel `#F9FAFB` vs card `#F5F7FA` — panels are *lighter* than cards; dark panel `#1B1B1C` vs card `#232324` — panels are *darker* than cards).
- **Shadow Strategy:** See Elevation — edge shadow on panels, none on static cards.
- **Border:** 1px hairline.
- **Internal Padding:** 24px for cards. Panels draw per-region padding from {0, 1, 4, 6, 10, 14, 18}px; the header row is `padding: var(--spacer-8) var(--spacer-16)` — which resolves to **10px / 18px**, not 8/16 — followed by a hairline separator.

### Dialogs / Drawers

- **Shape:** 12px radius; max-width `min(520px, calc(100vw - 32px))` (form variant `min(560px, calc(100vw - 32px))`) or 360px for the drawer; max-height `calc(100dvh - 48px)` with a `100vh` fallback, plus safe-area padding, with a scrolling body so the header and footer stay pinned.
- **Background:** `--bg-base-secondary` for dialogs, `--bg-base-default` for drawers — the drawer sits a step lighter than a dialog on purpose.
- **Elevation:** the dialog shadow step (24px/64px ink at 14%, plus a 4px/16px contact shadow).
- **Structure:** header and footer are separated by spacing only — neither gets a `border-bottom`/`border-top`, which is why the dialog reads as one surface rather than three stacked bands.
- **Scrim:** `.modal-overlay` is a `color-mix()` tint of the page ground at 60% plus `backdrop-filter: blur(4px)`, so the page dissolves rather than simply dimming.
- **Rendered at the viewport root:** every shared `Modal` dialog is teleported to `document.body`, escaping the sidebar or floating-window transform containing block so a phone never clips it. The overlay is `position: fixed; inset: 0` against the viewport, and the panel keeps `env(safe-area-inset-*)` padding inside the viewport bound. Focus trap, Esc closing only the topmost layer, and body scroll lock are unchanged.
- **Modal by definition, and it shows:** `aria-modal="true"`, focus moves into the panel on open and returns to the trigger on close, Tab cycles inside the panel, `body` scrolling is locked, and Esc closes only the topmost modal. These five are the definition of a modal here — a floating layer that skips them is not a modal, it is the next section's component.

### Non-modal floating window

The one **non-modal** floating layer in the system (#552). It is a generic container — a title bar, a body slot, and nothing else; what goes inside is the caller's business (the order ticket is the first user, #554).

- **Not a modal, and the three negatives are the definition, not options:** no scrim, no `body` scroll lock, no focus stealing on open. It declares `role="dialog"` **without** `aria-modal` — assistive technology then knows the region exists while the page behind it stays operable. It must not be built on `Modal.vue`: that component owns a singleton focus-trap stack, and wiring a floating layer into it would make one Esc close two layers and would hand focus restoration to the wrong element.
- **Elevation:** `--shadow-overlay`, never `--shadow-sm/lg/xl`. It floats over dense, variable-brightness tables and must keep a readable edge; the legacy shadow utilities are hardcoded black and were explicitly retired for new floating layers (see Elevation & Depth).
- **Layer:** `z-index: 600` — above the sidebar (300), topbar (90) and dropdowns (200–210), below the modal scrim (1000) and the toasts (9999). The full band table lives in one place, the header comment of `assets/css/layout.css`; that comment is the registry, and a new floating layer adds its value there rather than inventing a literal. The rule itself: **modal work wins over background chrome, and notifications are always visible** — hence the window sits under both.
- **Close order ≠ layer order:** "Esc closes the topmost layer" is ordered by *when a layer opened*, not by its z-index, because this window is persistent — it can sit on screen for minutes and a modal may open and close above it. Ordering by z-index would make the next Esc close the window the user is already looking at. The single source for close order is `composables/overlayStack.ts`; modals and this window both register there.
- **Drag:** Pointer Events with **pointer capture**, not global `mousemove`/`mouseup`. With capture the events stay directed at the handle even when the pointer leaves the window or the browser chrome, so `pointerup` always arrives and a fast drag cannot strand the window mid-flight. The splitter drags elsewhere in the app use global listeners; this component deliberately does not copy them.
- **Keyboard:** the title bar is itself focusable (`tabindex="0"` when draggable) and arrow keys nudge the window (10px, 50px with Shift); a reset button is always present (it restores position, and for a resizable window also the default size). For a resizable window the right-edge, bottom-edge and corner handles are focusable too and arrow keys resize the matching axis (10px, 50px with Shift). A window that can only be moved by mouse would trap keyboard users — but note the arrow keys only work once the bar actually holds focus, which is why it must be focusable rather than relying on keydown bubbling out of its buttons.
- **Focus on close:** the window never moves focus when it opens (that is the non-modal definition), but the user can click *into* it. If focus is inside when it closes, it is returned to the element that held focus on entry; otherwise focus is left alone. Without this, unmounting strands keyboard users on `document.body`.
- **Three forms, one component:** desktop (≥1024) free drag with remembered position; tablet (768–1023) the same window snapping to the left/right edge with ≥44px touch targets; phone (<768) a **bottom sheet** that cannot be dragged freely — it pulls up toward full screen and slides down to collapse. Position memory is keyed by **window scope and viewport tier** (`base`/`sm`/`md`/`lg`/`xl`), not synced across devices: each tier remembers coordinates legal for its own viewport, so switching tiers back restores what the user chose rather than whatever the clamp last produced.
- **Never off-screen:** every move is clamped so at least 48px of the window stays in the viewport, the top edge never goes negative (the title bar is the only drag handle and holds the close button), and a resize re-clamps — otherwise shrinking the window loses the floating layer with no way to bring it back.
- **Structure:** the title bar holds the title plus reset and close; controls on the handle carry `data-no-drag` so clicking them does not start a drag. The gutter is `--spacer-8`, the bar is `--spacer-40` tall (44px — the token name is the design-tool's suffix, not the pixel value; see Navigation for the same trap), buttons are `--spacer-40` square, and content padding is `--spacer-12`. All values are tokens.
- **Size:** the shared default is 420×520; a caller whose content is denser may pass a compact `size` (the order ticket opens 400 wide; its height stays content-driven, with the nominal box used only for viewport clamping). Two hosts opt into resizing: the strategy console (default 560×600, desktop height real) and the strategy file workspace (default 880×640, clamped to `min(640, viewport height − 48)`, desktop height real). The order ticket keeps `resizable=false` and stays fixed-size; the phone form still ignores desktop pixel sizes — the bottom sheet is driven by the snap state, not by a desktop pixel size.
- **Resizable (opt-in, strategy console and strategy file workspace hosts):** the shared window's opt-in `resizable` capability is one implementation, enabled only by the strategy console and the strategy file workspace hosts; the order ticket and the phone bottom sheet cannot be resized. On desktop/tablet the right edge, bottom edge, and bottom-right corner are drag handles (the corner changes width and height together). The strategy console opens at 560×600 with a 360×320 minimum (desktop height clamped to `min(600, viewport height − 48)`); the strategy file workspace opens at 880×640 with a 480×360 minimum (desktop height clamped to `min(640, viewport height − 48)`). Both share the viewport − 48 maximum. After a drag or resize the position re-clamps under the existing never-off-screen rule, and a resizable window is kept wholly inside the viewport (fixed-size callers keep the existing at-least-48px-visible rule).
- **Maximize / restore:** the shared window also gains an opt-in maximize/restore control in the title bar (the strategy file workspace enables it for focused editing): maximize fills the viewport, restore returns to the previous geometry, and reset restores the default position and size and leaves maximize. The control is keyboard reachable and announces its state by accessible name; the maximized state is remembered with the window's position and size in local per-user storage.
- **Resizable layout:** the title bar stays fixed, the log area flex-fills the remaining height and scrolls internally (the old 60vh cap is gone), and the input area stays pinned to the bottom; the window itself never leaves the viewport.
- **Size memory:** width and height are remembered in local `localStorage` keyed by window identity plus viewport tier (the same scope and tier rules as position memory); an untouched strategy console uses 560×600 and an untouched strategy file workspace uses 880×640, and sizes are not synced across devices (ADR 0084's ruling on window pixel geometry). The file workspace keeps its own scope (`dzstrategyfiles`), separate from the console's and the order ticket's.


### Order ticket (下单板)

The floating window's first content (#554): a form for the rare **operational manual order** (ADR 0066). It is not a trading terminal — no live quotes, no charts, no market-data integration; the price is typed by hand, and the quote ladder it shows is placeholder only. Entry points are admin-only in the UI, but the server is the authority (403 `admin_required`). It is deliberately small (`ORDER_TICKET_WINDOW_SIZE`): **400 wide** and roughly 410 tall — a ticket you fill and close, not a workspace; it keeps `resizable=false` and that fixed size is not user-adjustable. The layout is the trading-terminal one the user pointed at: every row is **label on the left, control on the right**, and the third column is a **quote ladder** (涨停 / 卖一 / 最新 / 买一 / 跌停) that spans exactly the five rows from 合约 to 价格, so the eye can compare the ticket against "the market" without moving.

- **Density over explanation.** Trader-facing chrome only, in the terminal's row grammar (label · control · market). There is no "why this account is unavailable" paragraph (the reason lives in the dropdown item itself), no price-decimals reference, no position snapshot, and no persistent status line — the consequences an operator already knows are not spelled out on screen.
- **Unavailable accounts stay visible, disabled.** The account dropdown lists not-yet-ready accounts too, labelled with the reason (`账户 B（未登录）`) and rendered as disabled items: hiding them would leave the operator wondering where an account went. The same applies to any future "exists but cannot be used" option.
- **Red buys, green sells.** Direction is a two-way radio group in the market's own colour convention: the 买入 label is always `--color-rise`, 卖出 is always `--color-fall` (not only when selected), and the submit button inherits the side's colour. The eye should read which side the order is on before reading any text. The submit button uses the large-text step (`--body-lg-font-size`, 20px, weight 600) on the solid rise/fall ground, which puts the white label in WCAG's large-text 3:1 band (rise 4.09:1, fall 3.46:1); 4.5:1 would require re-tuning the rise/fall hues, which belongs to the market-colour work, not here.
- **The button is the confirmation.** Its label is the action summary — `买入开仓 3 手` — and there is no second confirmation dialog; the form is the review surface. `Auto` open/close is never sent, and open/close stays a four-way explicit choice (开仓 / 平仓 / 平今 / 平昨).
- **No implicit submission from fields.** Enter inside a text field never submits — the handler is cancelled at the form level, because an IME candidate confirmation must not become a real order. Submission goes through the button only.
- **Prefill never submits.** Double-clicking a position row — or its inline 「下单」 button, or Enter on the focused row — fills a closing order: side opposite the net position, volume `|net|`, effect 平仓, price left empty. The blank price is deliberate: with no market data, a guessed price would be worse than making the user type one.
- **Quotes are placeholders, not fake data.** The vertical quote ladder keeps the terminal slots (涨停 / 卖一 / 最新 / 买一 / 跌停) filled with `—`, coloured with the market palette (涨停/买一 rise, 卖一/跌停 fall, 最新 neutral). WebUI has no market-data feed yet, and inventing numbers on an order ticket is worse than an obvious hole. The ladder is `align-self: stretch` inside the grid: it must span the same five rows as the form, otherwise "compare with the market" stops working silently.
- **Feedback is terminal-local only.** Submitting shows the persistent inline receipt (`已提交，委托编号 N`, ADR 0080 decision 4); pure frontend validation, a submit-request failure and the 5s waiting timeout also stay local. Backend asynchronous failures all travel through the message center as `NOTIFY_UI` entries — `popup` only decides whether an entry also raises a persistent toast — and `ORDER_REPORT` is data-plane only: it updates order state and closes the panel's waiting state, it never drives a toast. Neither the order ticket nor the reprice dialog synthesizes a backend failure from `remark`; the old `ORDER_REPORT(Rejected)` → 「委托被拒」 local toast and its accepted-duplication wording are deleted, and the reprice dialog shows a rejected new order by its new order id only (the reason lives in the message center). After the matching `order_id` report or a 5s timeout the button returns to normal (a timeout only says "not confirmed", never "failed"), and the order list is the durable record. The form keeps its values so a similar next order is one edit away.
- **The strategy field is a strategy ID.** Its label is 策略ID; its default, reopen and empty-value submit all send `/manual`. Candidates list only running strategy IDs, never historical ones; the operator may type any legal strategy ID (registered or not) with immediate front-end feedback and the backend as authority. `/external`, `/sync` and any other `/` value are rejected; a legal but unregistered ID is kept as entered and shows 「未匹配到已注册策略，将按原样归属」, while a case-insensitive match resolves to the registered canonical ID. Historical `/external` / `/sync` rows display as they are.
- **Candidates are pulled, not streamed.** Instrument suggestions and the exchange chip come from one `/positions` + `/orders` fetch when the panel opens; the panel never subscribes to trade pushes and never borrows a page-scoped store — a panel that outlives route changes must not inherit that lifecycle.
- **Dropdowns are the design system's, not the OS's.** Account and open/close use `Dropdown` (`--bg-menu` popup), never a bare `<select>`: the native popup ignores the theme and reads as a different product. The quote-ladder values and the exchange code use the metric font with `tabular-nums`; the exchange chip reuses the `.ds-input` skin so it is exactly as tall as a field.
- **Hints do not eat the panel.** The strategy side-effect warning and the "quotes are not live" note exist for screen readers and hover as `aria-describedby` text on visually-hidden spans plus `title`; nothing explanatory is printed on the ticket. The account reasons live inside the disabled dropdown items, where they are needed at the moment of choice.
- **Text selection is off, editing is on.** The order-ticket panel root disables text selection (including `-webkit-user-select`), and non-input areas also suppress the long-press callout, so rapid clicks and double-clicks never paint a blue selection. `input`, `textarea`, `select`, and `[contenteditable]` restore `user-select: text` so fields remain editable and selectable. The rule is scoped to the order-ticket panel root and does not touch other floating windows or modals.


### Strategy file workspace

The shared `FloatingWindow`'s second admin workspace (ADR 0099), replacing the retired 520px 「查看内容」 `Modal` (#1008/#1009): a non-modal, App-level host that survives route changes with its own state, scope and storage, isolated from the strategy console and the order ticket. Admin only (entry hidden for non-admins; the server is the authority). Desktop drag/resize with local position/size memory per user and viewport tier (never synced across devices), tablet edge snap, phone bottom sheet near full screen, and maximize for focused editing (see Non-modal floating window).

- **Delivery status:** the read-only workspace (browse / preview / download, registered shortcut entries, maximize / restore, per-user position/size memory) ships in #1313; text editing, explicit save, dirty/switch confirmation and ETag conflict handling ship in #1314; file management and transfer isolation ship in #1315; audit / trash / version recovery ship in #1316.

- **Root and shortcuts.** The tree root is the strategy's `work_dir` (defaults to the entry executable's parent directory, the runtime strategy home). Registered `exe` / `config_path` / `readme_path` / `logs_dir` outside the root form a fixed 「已登记快捷入口」 group and open inside the same workspace (file, log view or binary metadata — never an external jump); registered files inside the root stay visible in the tree and pinned. There is no arbitrary absolute-path input.
- **Read-only vs writable.** Every operation is admin only and gated by the strategy's process state, never by OS file locks. A protected strategy (Starting / Running / Stopping, restart pending, or enabled while stopped) is read-only: browse, preview, download, create empty files/directories, upload only to non-existent targets; existing-text edits, overwriting uploads, delete and rename are rejected. A writable strategy (`!enabled && Stopped`, or `Crashed && !restart_pending`) gets the full manager for every file in the root, including the entry executable and logs; rename is same-directory only (no cross-directory move — see below); the entry executable can only be replaced by binary upload (never text-edited), and destructive actions on the executable or logs require explicit confirmation. Config edits still reuse the existing editable gate, syntax checks, 1 MiB limit, ETag and atomic write — one implementation.
- **Types and size limits.** Text vs binary is sniffed from extension, shebang/first line and the first 8 KB (NUL / strict UTF-8); unknown extensions fall back to plaintext. Binary files never open in the editor — metadata and download only (which fixes the garbled entry executable). Editable text is ≤1 MiB; larger text opens read-only showing the first 1 MiB with a truncation notice plus full download, and a truncated view is never written back. Logs preview the last ~256 KiB (line-aligned) read-only with manual refresh and full download. Nothing loads a whole large file into memory: the API supports offset/segmented reads and Range.
- **Editing model.** Multiple tabs, CodeMirror 6 with lazy language packs (Python, C/C++, JSON, YAML, TOML, INI, Markdown, Shell, plaintext; Markdown preview via SafeMarkdown; syntax colours are the GitHub Light/Dark HighlightStyle — see Code & syntax highlighting, #1373), dirty dots, close/switch confirmation, explicit save (Ctrl/Cmd+S intercepted) and no autosave. Saves carry ETag; a conflict offers compare / reload / discard. No Monaco, LSP, IntelliSense, minimap or terminal.
- **Recoverability and audit.** Deletes go to a trash; saves and overwrites keep prior-version snapshots. Contents live in the `$DZTRADER_HOME` independent backup area; platform.db stores audit rows and backup metadata only (never file contents). Audit covers save/upload/download/create/delete/rename/restore, failures included (historical `move` audit rows remain displayable, but #1380 retires the move action); default retention is 5 versions / 30 days and 90 days of audit, configurable. The workspace exposes operation history, trash and history views with restore. v1 does not introduce Git.
- **Backend and transport isolation.** One file implementation: the workspace API addresses strategy + root-relative path, and the old `?kind=` endpoints map onto the same implementation as registered shortcut entrances. Disk IO, hashing and content sniffing run on a worker thread pool, never on dzweb's single Drogon IO thread; concurrent transfers default to 2 with a timeout, uploads travel as raw bytes/streaming (not JSON/base64), downloads stream with Range, and the v1 upload cap is 4 MiB. The global JSON body limit is unchanged.


- **Rename replaces move (#1380, target).** There is no cross-directory move: no 「移动」 entry is offered, and the server-side `/files/move` endpoint is deleted without a compatibility layer. A same-directory `/files/rename` replaces it (root-relative path + new file name; the name never contains a directory separator). The rename dialog edits only the file name — it cannot input a directory — and F2 on a focused row opens it. Read-only / protected strategies reject rename; writable strategies allow it; existing write gates, the protected-registry strong confirmation, `file_exists` 409 / `file_busy` and the audit action `rename` keep their semantics, and directory rename follows the same rules.
- **Replacement only through the conflict dialog (#1380 / #1381, target).** Rows no longer carry a 「替换」 button. Replacement happens only when an upload, drop or paste hits an existing same-name target, which opens a 「替换 / 取消」 dialog: cancel leaves the original file untouched, a protected target still takes the strong confirmation, and server 409 `file_exists` / `confirmation_required` map onto the same dialog.
- **Row 「⋯」 menu (#1380, target).** Every file and directory row has a 「⋯」 button that opens a menu reusing and extending `MoreMenu` (icons, separators, flip-up near the bottom edge, viewport clamping, focus return). File items are 重命名 (also F2) / 下载 / 删除; directory items are 重命名 / 删除 (directories are not downloadable). Delete uses the danger colour; it first confirms and says the item goes to the trash and can be restored, with the strong confirmation for protected files. In read-only / protected state the buttons stay present but disabled with a written reason. Download fires from the row menu through the existing streaming endpoint without opening the file; the preview toolbar's download stays (same implementation). On desktop with a fine pointer 「⋯」 appears on row hover or keyboard focus; under `(hover: none)` touch it is always visible, with a 44px hit area.
- **Toolbar and title row (#1381, target).** 新建文件 / 新建目录 / 上传 move to an icon-button group at the right side of the workspace content title row; 操作记录 / 回收站 fold into the 「⋯」 more menu at the right of that same row. The title duplicated with the floating window's title bar is deduplicated from the content row. The shared `FloatingWindow` window title bar is not modified — file operations do not enter the window chrome and no header slot is added. The existing new-file / upload dialogs keep their behaviour and gates.
- **Drop-in and paste upload (#1381, target).** Dragging local files into the workspace (`dragover` / `drop`) and pasting clipboard files with Ctrl/Cmd+V upload them. Drop target: a directory row → that directory; blank area or paste → the currently selected directory (the parent directory when a file is selected; the root when nothing is selected). Multiple files are pre-checked as one batch: any conflict opens one dialog listing the conflicting files; [替换] overwrites the conflicting entries and continues uploading the non-conflicting ones, [取消] aborts the whole batch and uploads nothing. Protected files still take the strong confirmation; the 4 MiB upload cap, concurrency of 2 and the read-only gate (new targets uploadable, overwrites only when writable) are unchanged. The single-file 「上传」 button and upload dialog stay — they are the required entry on phones where drag is unavailable. Drop and conflict handling reuse the existing upload flow; there is no second upload implementation.
- **Implementation status.** The delivery facts of #1313–#1316 above are current; the rename / row menu / conflict-dialog behaviour is targeted by #1380 and the toolbar relocation / drop-paste / batch-conflict behaviour by #1381, neither claimed as shipped here.

### File type icons

File-type icons are the one chromatic exception in the chrome (see The Achromatic Chrome Rule). The file tree, editor tabs and preview share a single extension mapping and render **Material Icon Theme** (MIT) icons from a vendored common subset (`apps/webui/frontend/public/icons/material/`, 15 file-type icons plus `LICENSE` and `VENDORED.md`) — so there is no runtime network dependency; directory folder glyphs stay monochrome built-ins. BIN / LOG and registered text badges do not change, and monochrome UI icons (navigation, buttons, toolbars) stay monochrome; only file-type identification gains hue. Landed in #1374.

### Notifications (toasts)

- **Nature:** A bottom-right stack that never blocks input — `z-index: 9999`, pointer events only on the cards themselves. Entries with `duration = 0` are *persistent* (no auto-dismiss) but are **visually identical** to transient ones: how long a card stays is not a visual property (ADR 0060 决策 3). Two independent capacity quotas (ADR 0063): up to 3 transient cards (extra ones queue), and up to 3 persistent cards (a fourth closes the oldest — persistent cards only leave on manual close, so queueing them would mean never showing them).
- **Surface:** `--bg-elevated` (opaque; light `#FFFFFF`, dark `#2C2C2E` — a step above `--bg-base-secondary`), 1px `--border-neutral-l2`, `--shadow-overlay`, `--radius-12` (the container step of the 8-and-12 rule).
- **Geometry:** `min(360px, calc(100vw - 2 * var(--spacer-20)))` wide at every level, so a stack reads as one object rather than a pile of differently sized fragments; 24px from the right and bottom edges; 10px between cards; 12px padding (14px on the icon edge); 16px icon; 20px close button.
- **Severity is the icon, never the skin:** success `check`, info `info`, warning `warning_line`, error `Error`, tinted with the matching `--status-*-default`. Body, border, and text are identical at all four levels. A tinted variant per level would be four components pretending to be one, and a hue that carries meaning only as a ground disappears in greyscale — the icon's shape survives.
- **No countdown bar:** a coloured edge that encodes both severity and remaining time does two jobs badly (The One Job Rule), and it was the only continuously moving element on the page. Auto-dismiss timing is conveyed by hover/focus pausing the timer, not by a shrinking line.
- **Motion:** enter 200ms with `cubic-bezier(0.16, 1, 0.3, 1)`, leave 150ms with `cubic-bezier(0.4, 0, 1, 1)` (leaving is faster), 8px rise. Under `prefers-reduced-motion` the translation is dropped and the fade remains.
- **Accessibility:** one `aria-live="polite"` region covers all entries; error entries carry their own `role="alert"`; the close control has an accessible name and is keyboard reachable.
- **Folded entries show their latest event.** The message center and the dashboard message panel show a folded entry's latest event with ×count (the newest item of its bounded recent history, at most 20 timestamp + original-message entries); an entry expands to show those recent N events, and old data without recent falls back to the top-level first message. When `count` exceeds the recent history length the line reads 「最近 N 条，共 count 次」. A folded entry (`count > 1`) never raises another toast.

| Light theme | Dark theme |
| --- | --- |
| ![Toast in light theme](docs/images/toast-light.png) | ![Toast in dark theme](docs/images/toast-dark.png) |

### Inputs / Fields

- **Style:** 32px min-height, 8px radius, overlay-l1 ground, hairline border. Placeholder in ink-tertiary.
- **Focus:** Border thickens to 2px and steps to `--border-neutral-l3`. The ground does not change — the field stays the same color while focused, so typing does not flash.
- **Error / Disabled:** Error swaps the border to status-error. Disabled drops to paper-secondary ground with ink-disabled text.
- **Shared implementation (landed in #1376):** Every text field, native select and textarea consumes the shared atoms in `components.css`. `.ds-input` is a wrapper (`div` or `span`, a flex container) holding the native `<input>` — never put `.ds-input` directly on the `<input>` itself. `.ds-select` goes on the native `<select>`, paired with a `.ds-select-wrap` wrapper and a `.ds-select__icon` chevron; `.ds-textarea` goes directly on the `<textarea>`. Focus, error, disabled and cursor semantics come from the shared classes (selector-family hover lives on the shared dropdown / date / time classes); a `@supports selector(:has(*))`-guarded rule lets the `.ds-input` wrapper present the disabled ground when its inner input is disabled (older browsers keep the previous appearance).
- **Local hooks only:** A local class may remain only as a geometry / typography / layout hook where an existing field's geometry must not change: the 24px data-browser filter fields (`data-view__filter-input`, `data-view__filter-select`), the 18px inline numeric fields (`shm-num-input`, with `settings-view__num` as its width hook), the 20px inline-editable frontend address (`fe-address-input`), and the console's terminal-font textarea (`strategy-console__textarea`), together with `strategy-file-workspace__filter`, `strategy-file-workspace__action-input`, `td-settlement__select`, `import-wizard__date-input`, `log-viewer__search`, `um-search-input`, `risk-threshold__input`, `dialog-row__control`, `order-ticket__instrument`, `td-form__frontend-address` and `td-form__frontend-label`. These hooks keep only display / flex / alignment / gap / size / spacing / padding / margin / radius / typography / positioning / white-space / resize; they never re-declare appearance or interaction (border, background, color, cursor, transition, opacity, outline, box-shadow, hover, focus, disabled) — those come from the shared classes.
- **Touch and hover:** Selector-family `:hover` rules are wrapped in `@media (hover: hover)` so hover does not stick on touch; under `@media (pointer: coarse)` the shared fields and selector triggers / items carry a 44px hit area (datepicker day cells add only `min-height: 44px` / `height: auto`, no width change because their column width is bound to the 7-column grid; the coarse block sits at the end of `components.css` so it wins source order over the base 32px rules), the compact local hooks restore 44px in their own scoped styles, and the 16px field font-size floor stays unchanged.
- **Exempt structures (registered and machine-checked in `inputFamily.spec.ts`):** `input[type="file"]` (including the workspace's visually-hidden replace input `strategy-file-tree__replace-input`) is not a text field; the order-ticket exchange chip (`order-ticket__exchange`) is a static readout reusing the `.ds-input` skin with its own monospace typography. The unused `.stepper input` compound stepper in `components.css` stays as-is — dead code this ticket does not delete (not machine-checked here).

### Text selection

Text selection is grey, not blue, in both themes (scheme B; landed in #1373). Two tokens carry it: `--selection-bg` (light `#D4D4D4`, dark `#43454A`) and `--selection-fg` (the theme's normal text colour — selection never re-colours the text). The rule covers every selection surface: ordinary text, `.ds-input` fields (inner `input`), `.ds-textarea`, and the CodeMirror selection layer. CodeMirror's `drawSelection` does not use CSS `::selection`, so the editor theme extension feeds the same `--selection-bg` / `--selection-fg` tokens to its selection layer. The old `.ds-input input::selection` ground (which used `--bg-base-tertiary` and was nearly invisible in light mode), the `.ds-input` inner-input / `.ds-textarea` gaps that fell back to the browser default blue, and CodeMirror's default lavender selection are all replaced; the browser default blue no longer appears.

Existing no-select regions are unchanged: every dashboard panel except 消息 disables text selection (see Tables — Dashboard text selection), the order-ticket panel root disables selection while its fields stay editable (see Order ticket), and selection stays suppressed during drags as before. Form controls keep normal editing and selection.

### Code & syntax highlighting

Strategy file preview and the configuration editor use CodeMirror 6 with the **GitHub Light / Dark HighlightStyle** — the same pair DSH's code viewer uses — and switch with the app's light/dark theme; the dark theme never reuses the light theme's hard-coded highlight colours. The log viewer keeps its existing text pipeline, but its VSCode Light+ / Dark+ `--log-*` palette is unified to the same GitHub palette, with light and dark defined symmetrically. No new syntax-highlighting library (Shiki, Monaco, etc.) is introduced, and the language packs, saving, ETag and other editor behaviours stay unchanged. Landed in #1373.

### Strategy management form

The add / edit strategy dialog does not ask for **策略 ID** or **类型**: both are derived server-side from the entry filename (see contract process). The edit dialog shows them read-only — the name field labelled 策略ID and the type rendered as its display value (二进制可执行文件 / Python 脚本, contract rest §4; API / storage still `native` / `python`). The form keeps 入口路径, 工作目录, 启动参数, 环境变量, 可选路径 fields, with these rules:

- **Python 解释器** is rendered only when the derived kind is python (`.py`, case-insensitive); it is absent for native entries and the value is cleared/ignored if the path changes to native. Blank means automatic resolution.
- **行情源** is a dropdown over registered `dzmd_*` sources, not free text. A registered-but-stopped source is selectable and carries an inline warning that starting the strategy will wait for it to become ready; an edit dialog keeps an unregistered legacy value as a warned option so opening it cannot silently drop the value. The backend still rejects unregistered sources on registration/update.
- **重启策略** uses standard controls instead of a JSON textarea: a 崩溃后自动重启 checkbox (off by default), a 最大重启次数 number input (at least 1 while enabled; default 3), and a 退避基数（秒） number input (default 5; wait for attempt N is N × base, minimum 1 s). The form always submits the explicit `{enabled, max_attempts, backoff_sec}` triple. `args` / `env` stay JSON text areas — they are free-form.
- **Success closes and resets the dialog.** The success signal is the WS `strategy_register_result{ok:true}` matching the current `request_id`; HTTP 202 only means accepted. When that result arrives, the add dialog closes immediately and resets its form and registration state (the next open is blank), the strategy list refreshes as before, and there is neither in-dialog success copy nor a success toast. While waiting on the 202, and on failure (HTTP 4xx/503/timeout, WS `ok:false`), the dialog stays open, shows the error, and allows retry; a result for a different or late `request_id` leaves the current dialog untouched. The in-flight close guard remains.
- **Path browsing (target state; implementation ticket #1379 — not yet landed).** Six path fields carry a 「浏览」 button: 入口路径, 工作目录, Python 解释器 (shown only for `.py` strategies, as above), 配置文件路径, 简介文件路径, 日志目录. 入口路径 / Python 解释器 / 配置文件路径 / 简介文件路径 open a file picker; 工作目录 / 日志目录 open a directory picker. One shared **path picker**（路径选择器）component serves them all: it browses the server filesystem read-only through the admin-only directory endpoint (non-admins get 403) and may browse any absolute server path — including `$DZTRADER_HOME` — with no path blacklist or whitelist. It starts in the directory of the field's current value (falling back to a default start when that value is empty or invalid), lets the user enter a directory, go up to the parent, shows a breadcrumb / path, and switches Windows drives on Windows. Picking an entry only fills the matching input — it never submits the form — and the input stays manually editable. Touch hit areas follow the 44px site standard. In edit mode the entry-path field is read-only, and its 「浏览」 button follows the field: disabled with a visible reason.
- **Path validation (ADR 0102; target state, implementation ticket #1379 — not yet landed; detailed in the process contract).** Strategy registration / update no longer refuses path content: the three existing rejections (a path containing `..`, `config_path` / `readme_path` / `logs_dir` pointing at the entry executable, or pointing at the system config files `dztraderd.json` / `webui.json`) are removed and the backend only requires a non-empty string; `work_dir` likewise only has to be non-empty. Paths written directly into `dztraderd.json` are equally unrestricted. This is a deliberate decision recorded in ADR 0102 and must not be treated as a missing validation to restore; the workspace `/files` endpoints keep their own root containment and symlink rules (see Strategy file workspace).

### Checkboxes, radios and sliders

The choice controls are three shared atoms in `components.css` with the same neutral-ink checked state as switches (ADR 0062 / spec #1366; landed in #1372, unified in #1377): `.ds-check` (a `<label>` wrapping a real `<input type="checkbox">` followed by `.ds-check__box`), `.ds-radio` (real `<input type="radio">` followed by `.ds-radio__dot`) and `.ds-slider` (a native `<input type="range">`).

- **Shared implementation (landed in #1377):** Every checkbox, radio and range input consumes the shared atoms — there is no raw native checkbox or hand-written switch left in a template. Checkboxes live in a `.ds-check` label (16px box, 4px radius (`--radius-4`), 40px min-height), radios in `.ds-radio` (16px dot with a 10px inner dot, 40px min-height), sliders on `.ds-slider` (4px track, 14px thumb). The real input is visually hidden (1×1 + `clip-path: inset(50%)`), not `display: none`, so it stays in the accessibility tree and focusable; the visual block (`__box` / `__dot` / `__track`) is always the input's immediate next sibling because the focus ring is drawn with the adjacent-sibling selector. Checked / indeterminate / radio-selected / slider states all use neutral ink `--bg-brand`; the success hue is never a control's checked state. Checked/on geometry and density are unchanged from before the unification.
- **Non-optimistic server-driven controls:** `.ds-radio` / `.ds-check` / `.ds-switch` share the same waiting visual: a `--pending` modifier (`ds-switch--pending`, `ds-radio--pending`, `ds-check--pending`) swaps the confirmed mark/thumb for a spinner, sets `pointer-events: none` and disables the input, while the ground (and the last confirmed checked value) stays untouched — waiting never reads as changed. Server-driven controls use the shared Vue components `SyncSwitch` / `SyncCheckbox` / `SyncRadio`, which reset the native checked property on click and emit only the requested value: a click sends the request, only server confirmation through `modelValue` flips the control, and a failure or timeout leaves the old state. Local form controls (checkbox / radio groups whose state is edited in a form before an explicit save) keep native local selection and use the CSS atoms directly. `SyncCheckbox` / `SyncRadio` mirror `SyncSwitch`'s accessibility contract (real input + `label` prop → `aria-label`; no `role="switch"`).
- **Disabled:** Disabled checkboxes/radios dim the visual box/dot to 0.5 opacity with `cursor: not-allowed`; `.ds-slider:disabled` dims to 0.5 and shows `not-allowed`; `.ds-switch--disabled` dims the whole label to 0.5. A disabled control keeps a reason carrier at its call site — a visible hint and/or a `title` attribute (matching the button family's `title` / `aria-label` / adjacent-text reason carriers).
- **Local hooks only:** A local class may remain only as a geometry / typography / layout hook where an existing control's geometry must not change — the dense table selection checkboxes (`td-fund__select`, `td-order__select`, `td-position__select`, `td-trade__select`, `td-transfer__select`; 36px rows keep `min-height: 0`, and `ds-check--dense` supplies the coarse 44×44 hit area), the compact table / form / dialog / header checkboxes (`front-table__check`, `dashboard-panel__check`, `td-form__check`, `td-form__check--fixed`, `td-columns__check`, `broker-card__radio`), the workspace hidden-file toggle (`strategy-file-workspace__hidden-toggle`, 12px typography) and the data-browser row select (`data-view__row-select`). These hooks keep only display / flex / alignment / gap / size / min-height / spacing / padding / margin / typography (text colour) / white-space; they never re-declare border, background, transition, opacity, cursor, outline, box-shadow, pointer-events, hover/focus/disabled/checked or pseudo-element rules. Composite exceptions are registered separately: `import-wizard__option` (selectable provider / product-class / scope / mode card wrapping a shared check/radio; keeps its local card border/background/selected ground) and `import-wizard__chip` (exchange chip), and `order-ticket__direction` (a radio group whose checked dot and label use the market's rise/fall hues per the Order ticket rule — the one semantic colour exception; its compact 32px row height is restricted to `@media (pointer: fine)` so coarse keeps the 44px target).
- **Touch and hover:** Toggle-family `:hover` rules are wrapped in `@media (hover: hover)` (the import-wizard option card hover is the only one; it does not stick on touch). Under `@media (pointer: coarse)` the coarse block at the end of `components.css` (after the base rules, so source order wins) sets 44px hit areas: `.ds-check` / `.ds-radio` `min-height: 44px`, transparent 44×44 pseudo-elements for `.ds-check--dense::after` and `.ds-switch::after` (so the capsule and 36px table rows are not deformed), and a 44px control box for `.ds-slider` whose visible track stays 4px. Compact hooks restore 44px in their own scoped coarse rules (`dashboard-panel__check`, `td-form__check`, `broker-card__radio`, `strategy-file-workspace__hidden-toggle`, `import-wizard__chip`); `import-wizard__option` cards are already taller than 44px. Breakpoints are unchanged.

### Switches

The binary write control for "this group is on or off" (`SyncSwitch`). It is a checkbox in the accessibility tree, skinned as a track and thumb; `role="switch"` is deliberately **not** added, because it would need a second `aria-checked` source that can drift from `:checked` (#379).

- **Shared implementation (landed in #1377):** `SyncSwitch` is the single switch implementation used by every switch call site (including the log viewer's 实时 switch, which previously hand-wrote the `.ds-switch` markup), and its visuals live in the shared `.ds-switch` / `--sm` / `--pending` / `--disabled` rules in `components.css` — hand-written `.ds-switch` markup outside the component is machine-checked to be gone. The label itself carries no words; call sites pass `label` and render the state next to it.
- **Sizes:** 36×20 standard; 28×16 `sm` for card-internal controls (`size="sm"`) — the standard switch is too heavy inside a card header. Never sized by content. The thumb is 16px / 12px and travels to the far end of the track when on.
- **Semantics — non-optimistic, always:** the caller does not flip the value when the click arrives. The click emits the *requested* value, the thumb stays where it was, and a pending spinner replaces it until the server confirms — only then does the authoritative state arrive through `modelValue`. A failed write leaves the switch in its old position; the rollback is the absence of a change, never a second animation. Never turn this into an optimistic toggle: a switch that moves first and returns later makes the operator believe a write happened.
- **State colours (neutral ink; ADR 0062 + spec #1366, landed in #1372):** off is `--bg-overlay-l3` ground with a `--border-neutral-l1` border; on sets both to **neutral ink** — `--bg-brand` (light `#0F1115` / dark `#F9FAFB`); the success green (`--status-success-default`) is no longer the switch's on state. The thumb is `--special-white` when off and `--bg-base-default` when on. Pending swaps the filled thumb for a 2px ring (trimmed `--bg-overlay-l3` with a `--icon-secondary` top edge, spinning) and disables pointer events — the ground keeps the last **confirmed** state, so "waiting" never reads as "changed". The non-optimistic waiting semantics are preserved unchanged: a click does not flip the value, a spinner shows while waiting, only server confirmation flips it, and a failure or timeout leaves the old state.
- **Never the only indication:** the switch is a pure graphic, so the surrounding interface owns the words. Every call site renders the state as text beside it (`已启用` / `未启用`, or the domain wording) and passes `label` so the `<input>` gets an accessible name; colour alone is not a state report. The former gaps on the monitor view's 显示全部网卡 switch and user management's 登录失败锁定 switch are closed in #1377, and the log viewer's 实时 switch shows 已开启 / 已关闭.
- **Disabled:** `cursor: not-allowed` plus 0.5 opacity on the whole label via the shared `.ds-switch--disabled` rule, and the `disabled` attribute on the `<input>` so assistive technology reports it. A read-only (non-admin) switch carries a reason carrier — a visible hint and/or `title` (e.g. the monitor view's non-admin hint, the risk panel's switch `title`); a disabled switch with no explanation is the same defect as a disabled button with no explanation.
- **Focus and touch:** the focus ring is drawn on `.ds-switch__track` (the 1×1 clipped input cannot show one) with the global ring tokens and a 2px offset — an *outer* ring, because the on-state neutral-ink track and the ink ring fall below 3:1. Under `pointer: coarse` the control keeps its visual size and gains a transparent 44×44 hit area from the end-of-file coarse block; stretching the capsule with `min-height` would deform it.

### Tabs and segmented controls

The two "pick one of N" patterns are one shared family (landed in `#1378`, machine-checked by `tabFamily.spec.ts`): **segmented controls** switch a mode in place and **tabs** switch a view content area. Both are button groups, not ARIA tabs.

- **Shared implementation:** `SegmentedControl.vue` renders the shared `ds-segmented` / `ds-segmented__item` atoms (`.ds-segmented`, `.ds-segmented__item`); `Tabs.vue` renders the shared `ds-tabs` / `ds-tab` / `ds-tab__count` atoms (`.ds-tabs`, `.ds-tab`, `.ds-tab__count`). No template hand-writes `.ds-tab` / `.ds-tabs` / `.ds-tab__count` / `.ds-segmented` / `.ds-segmented__item` outside those two components — the call sites are MonitorView's view switch and the two TD dialogs' password-type / transfer-direction / customer-type groups (`SegmentedControl`), and SettingsView / LogsView / TradingDataView / UserManagementView (`Tabs`). The workspace file-tab strip (`strategy-file-workspace__tabs` / `__tab-item` / `__tab` / `__tab-label` / `__tab-dirty` / `__tab-close`) stays a **composite variant** with its own scoped chrome: it owns real `role="tablist"` / `role="tab"` / `role="tabpanel"` semantics, `aria-selected`, roving tabindex and Arrow / Home / End keyboard roaming, and is not migrated onto `.ds-tab`.
- **Semantics — buttons, not fake tabs:** mode switches and view tabs are `role="group"` button groups with `type="button"`, `aria-pressed` and `is-active`; they carry no `role="tablist"` / `role="tab"` and no `tabindex` (the #323 ruling: a pressed button states one fact and does not claim a panel association it does not manage). Real tablist semantics belong to the workspace strip, which actually manages panels and keyboard focus. Clicking the already-selected item or a disabled item emits nothing; a group-level `disabled` disables every item.
- **Geometry and density unchanged:** tabs sit in a flex row with `gap: var(--spacer-24)` (28px) and a 1px `--border-neutral-l1` bottom hairline; each tab keeps `padding: var(--spacer-12) 0` and its 2px active indicator (`--icon-default`), with no pill. Segmented controls keep the `.ds-btn--sm` desktop density — 24px tall, 8px radius, 10px horizontal padding, 12px label in the strong typography. The shared root defaults to a 4px inter-item gap (`--spacer-4`, as in MonitorView); the TD dialog hooks keep their pre-existing 10px gap (`--spacer-8`) so each call site's geometry is unchanged. The selected state is neutral ink `--bg-invert` (ADR 0062), never a status hue; hover steps to `--bg-overlay-l2` / `--bg-invert-hover`, active to `--bg-overlay-l3` / `--bg-invert-active`.
- **Disabled and counts:** `.ds-tab:disabled` and `.ds-segmented__item:disabled` use `cursor: not-allowed`; a disabled active tab's indicator drops to `--border-neutral-l2`, and a disabled active segment swaps to its dedicated `--bg-invert-disabled` / `--text-oninvert-disabled` pair (hover does not bounce back to the enabled ground). The count badge is the single shared `.ds-tab__count` atom with neutral overlay-l2 ground and tertiary text — it carries no status colour (the user management blacklist / whitelist counts share it).
- **Local hooks only:** call sites may keep a layout hook where existing geometry must not change — the segmented roots `monitor-view__view-switch`, `td-password__types`, `td-transfer__types` and the tab-bar spacing hooks `settings-view__tabs`, `log-browser__tabs`, `trading-data-view__tabs`, `um-tabs`. These scoped rules declare only display / flex / gap / margin / padding / width / position / top / z-index / background; appearance and interaction (colour, border, cursor, transition, hover, disabled) come from the shared atoms. The workspace strip's composite classes `strategy-file-workspace__tabs`, `strategy-file-workspace__tab-item`, `strategy-file-workspace__tab`, `strategy-file-workspace__tab-label`, `strategy-file-workspace__tab-dirty`, `strategy-file-workspace__tab-close` keep their own scoped appearance as the registered composite variant.
- **Touch and hover:** every tab-family `:hover` rule — `.ds-tab:hover`, the segmented hover / active-hover / disabled-hover suppressions, and the workspace `__tab` / `__tab-close` hovers — is wrapped in `@media (hover: hover)` so hover never sticks on touch. Under `@media (pointer: coarse)` the end-of-file #1378 coarse block (after the base rules, so source order wins) gives `.ds-tab` `min-height: 44px` and `.ds-segmented__item` `min-height: 44px; height: auto`; the workspace strip adds its own scoped coarse `min-height: 44px` for `__tab` and 44×44 for `__tab-close`. `layout.css` lists `.ds-tab` and `.ds-segmented__item` in the `touch-action: manipulation` selector table. Breakpoints are unchanged.

### Auto-login and schedule editors

The TD auto-login panel and the MD market-source schedule editor share the same left-clustered grammar:

- **Title row:** the title, its state, and the enable switch sit tightly together as one group — the switch is never pushed to the far edge of a wide panel.
- **Custom session rows:** each row runs start time → end time → cross-midnight tag + delete button in order, with the delete button immediately following the times. The old `margin-left: auto` that pushed delete to the far right is gone.
- **Width and feedback:** the block is width-capped so it does not stretch across a wide desktop, while keeping the existing hover row feedback and 44px touch hit areas.
- **Own stores, shared grammar:** both editors keep binding their own stores; this is a layout rule, not a mandate to extract a cross-domain shared component.

### Navigation

- **Style:** 32px min-height rows, 8px radius, 16px icon, 15px label, 12px gutter between icon and text. (The gutter is written as `var(--spacer-10)` in source — note that `--spacer-10` resolves to *12px*, not 10px; the token names are pixel values from a design-tool export and only some of them match their suffix.)
- **States:** Rest is ink-secondary; active is overlay-l2 ground with ink-strongest text; hover is a lighter overlay. No left-edge indicator bar — the filled pill is the indicator.
- **Collapsed:** Below `md` the sidebar becomes a 260px off-canvas drawer; on desktop it can collapse to a 56px rail showing icons only, with the brand text and labels hidden. The collapsed state persists per user locally (`dztrader:sidebar-collapsed:v1:<user_id>`) and is restored on reload / re-entry; mobile neither uses nor persists it. A closed mobile drawer is `inert` / `aria-hidden`; the mobile brand-row control is a close-drawer button, focus moves into the drawer on open and returns to the topbar trigger on close.
- **Order:** in the primary navigation 「日志」 sits immediately before 「系统设置」; the rest of the primary order is unchanged.

### Status Indicator (signature)

The system's most-used custom component: a single inline chip that renders one of five states (`idle` / `loading` / `done` / `failed` / `indeterminate`) from a `current`/`max` progress pair plus a caller-supplied `failed` flag. `failed` wins over the numeric mapping because a failed login chain stops at an intermediate `current` (ADR 0059) — only the caller knows that "still 3/10" means "authentication failed", not "still working". Colour encodes state, but the component always carries a text label — "已登录" / "登录中" / "未登录" / "未启动" / "失败" — so the state survives greyscale, colour-blindness, and a screenshot pasted into a chat. (In the loading and indeterminate states the badge text is hidden by CSS and the label moves to `.ds-status__progress-text`; the words are still on screen either way.) When the range is indeterminate it animates a bar back and forth rather than guessing a percentage. `mini` is a real compact mode (no vertical badge padding, 10px type, 48px bar) for dashboard panel rows and card headers.

**Contrast (closed, #509):** the old `done` and `idle` badges painted `-status-*-default` text on a 12% `-surface-l1` ground of the same hue (2.74:1 and 3.34:1), and `idle` reused the error hue for a merely-resting state. The four-state palette is now: `idle` neutral (`--text-secondary` on `--bg-overlay-l1`), `loading` brand/primary fill, `done` and `failed` on the tag component's paired `-on-surface` step (~5.8:1). The contrast debt is therefore closed; new status-bearing components should still copy the tag's pairing rather than inventing their own.

### Topbar service badges (MD / TD / STG)

Three service badges in the topbar — MD, TD, and STG — share one four-state visual language: `normal` (success colour + check), `warn` (warning colour + triangle), `danger` (error colour + cross), and `unknown` (neutral colour + dash). Colour and icon carry the state; the badges no longer flash or pulse. The resource-metric badges (CPU / memory / clock) are unaffected.

- **Process state stays instant, checks merge in.** The frontend keeps its immediate aggregation of process state (Running normal / Starting or Stopping warn / Stopped or Crashed danger / no matching process unknown). Once the first `system_alerts` payload arrives it merges the matching backend check: MD = process + `checks.md`, TD = process + `checks.td`, STG = process + `checks.stg`. Before the first payload arrives the backend checks do not participate. Merge priority is `danger > warn > unknown > normal`; a backend check that is unknown while the process is normal ends up unknown — unknown never passes as normal.
- **The badge is the details entry.** Each of the three badges is a focusable, clickable control (keeping its existing `id` anchor and accessible name) and activates on click, Enter, Space, or touch. It opens one unified details panel (the shared `Modal` or an existing drawer) that lists, per service, process issues (process name, state, reason) and backend check issues (the Chinese text with source / account / instrument / expected / actual fields as available). A normal service says 正常; an unknown service explains why it is unknown. Esc closes the panel, and on close focus returns to the triggering badge.

### Tables

Dense by default: 15px cells, 13px headers in ink-tertiary (uppercase outside the dashboard; the dashboard's in-panel headers drop the uppercase and step down to 11px), hairline row separators, first column promoted to ink-strongest. Numeric columns right-align with tabular figures in the mono face. Panel tables compress vertical cell padding to 6px, which lands body rows at 35px (22px line-height + 12px padding + 1px rule); the panel header row is a fixed 28px. A status table that shows 8 rows without scrolling beats one that shows 5 comfortably.

**Dashboard table borders (#1304, #1368).** Inside dashboard panels only, the tables switch to `border-collapse: separate; border-spacing: 0`; the global `.ds-table` keeps `collapse`. Each cell keeps a 1px transparent `border-bottom` for its box model and paints the visible rule itself with an inset bottom `box-shadow` (`--border-neutral-l1`); frozen cells do not declare `will-change`, so they stay out of separate compositing layers (the assumed cause of dropped fractional-pixel rules at non-integer zoom — real-browser 100% / 125% / 150% zoom acceptance is tracked as ⏳). The 1px rule therefore stays continuous while the sticky header and frozen columns move — at rest, during vertical or horizontal scrolling, in empty and single-row tables, and for both frozen and non-frozen columns — without changing header height, row height, column width, or table width.

**Column widths — one engine for every real table (ADR 0095).** Every real table on the site shares a single column-width engine: a pure measurement function, a composable, and one shared drag/reset UI. The default width is content-driven: `clamp(ceil(max(header width + extraHeaderWidth, widest loaded-row value for that column, explicit minWidth) + horizontal cell padding), 64, 640px)` — the widest value is taken over the loaded rows, never the visible rows, so virtual tables do not jitter while scrolling. Column `kind` stays as type metadata and does not participate in default or minimum width; an explicit `minWidth` is the only per-column minimum source (default 0), and a table with no loaded rows sizes from the header plus explicit `minWidth` only. Anything wider is capped at 640px: the cell truncates with an ellipsis and carries a `title` with the full text. Measurement uses each column's actual rendered font: a column may carry its own `cellFont` (the dashboard's fixed core first columns measure at 500 weight while ordinary cells measure at 400), and the truncation `title` check reads the same font as the width calculation. The horizontal scroll container and each table's sticky-column rule stay; the dashboard positions table freezes its first two columns and the dashboard 委托 / 资金 tables keep a frozen fixed core first column (see Dashboard three-table column model).

- **Overrides:** dragging a column boundary or nudging it with the keyboard creates a local override (64–1200px, 16px step, existing focus/keyboard accessibility kept); an override wins over the adaptive width and does not change when new data arrives. Double-clicking the boundary or 「重置列宽」 clears the override back to adaptive; double-clicking a column with no override is a no-op, and the shared resize handle's `title` and accessible name say 「双击恢复自动列宽」. Overrides live only in browser-local storage, scoped per user (the existing `dztrader:table-column-state:v1:<user_id>` key with the existing normalization — unknown columns ignored, new columns fall back to default order/visibility); they never enter cross-device sync (the server still rejects `widths`).
- **Scope:** the eight dense data tables (dashboard positions/funds/orders and trading-data orders/trades/positions/funds/transfers) keep the 「列」 settings dialog plus visibility/order cross-device sync. Every other native table adopts column widths only (local mode, no column-settings dialog, no new visibility/order controls). In #1179 the trading and strategy native tables adopted it — strategy list (`strategy:list`), trading-account card account table (`trading-accounts:interface-accounts`), daily transfer-serials table (`trading-accounts:transfer-serials`), market-source frontend table (`market-sources:frontends`), and the risk panels (`risk:pause`, `risk:stats-accounts`, `risk:threshold-inputs`, `risk:threshold-alerts`) — via the local-mode composable `useNativeTableColumnWidths`. In #1180 the admin/monitor native tables joined the same local mode: system-monitor clock server table (`monitor:clock-servers`), user-management users/blacklist/whitelist/login-history tables (`user-management:users`, `user-management:blacklist`, `user-management:whitelist`, `user-management:login-history`), log-analysis error aggregate table (`logs:error-aggregate`), and log-level control table (`logs:level-control`); tool/action columns stay fixed (`fixedWidth`) and out of adaptive sizing or dragging, compound/input columns declare an explicit `minWidth` and/or account for avatar / chip / monospace-font overhead in width measurement (titles are attached only when the measured text is actually truncated), and every table keeps a horizontal scroll container for narrow screens. The data browser now uses the same engine under page id `data-browser:<表名>` (widths only, per-user local storage, no column-settings dialog and no visibility/order controls); the legacy global key `dztrader:data-browser:column-widths:v1` is retired and its data is not migrated.
- **Exceptions:** tool columns (header checkbox / row select) and action columns declare a fixed width (`fixedWidth`) and do not participate in adaptive sizing or dragging; columns with input controls or compound rendering (tags, status dots, icons, avatars) declare an explicit `minWidth` or fold the real placeholder into width measurement (explicit `minWidth` is the only minimum-width source; `kind` does not affect widths); fixed core columns — positions 合约代码 / 持仓差值 / 账户净仓 / 策略净仓, 委托 合约, 资金 账户 — join the shared width engine (adaptive 64–640px, ellipsis + `title`, drag/keyboard override 64–1200px, reset) while remaining outside the column-settings dialog and not hideable / reorderable (that exclusion is about column order and visibility, not row sorting — fixed core columns still sort rows; see Row sorting; their overrides stay browser-local and never sync); native `.ds-table` cells carry 20px total horizontal padding (`--spacer-8` = 10px), so their text cells use `TableTextCell` with `max-width = column − 20`; native tables size to content (`width: max-content; min-width: 0`) so specified widths stay exact and wider tables scroll horizontally; non-table row lists (message center, log viewer, dashboard market/strategy/message panels) and plain-text settlement statements are out of scope. New tables declare only a page id and column metadata. No third-party table library is added, and long text does not wrap (virtual table row height stays 36px).

#### Row sorting

**Definition and scope.** Row sorting (「行排序」) is a view behaviour that changes the order of data rows by a column's value: three states — ascending → descending → off (back to the table's default order). It is separate from column ordering / column customization. It covers the eight dense data tables — dashboard positions / orders / funds and the trading-data page orders / trades / positions / funds / transfers. Every visible data column is sortable, including the fixed core columns; tool and action columns are not sortable and carry no sort entry point. Default row order is unchanged when sorting is off, and turning it off returns to that default with the existing paging behaviour. Sorting changes only row order — never column order, visibility or width. Fixed core columns may participate in row sorting while still staying outside the column-settings dialog and remaining not hideable / reorderable as columns (that exclusion is about column order and visibility; see the clarifications above and below). Implementation status: #1369 has landed the shared implementation (the row-sort state composable plus the shared column-header sort button; dashboard sortable headers reserve the direction-indicator width through column metadata `extraHeaderWidth`) and the four fully loaded tables (dashboard positions / funds, trading-data positions / funds); #1370 has landed the cursor-paged trading-data tables (orders / trades / transfers, server-side `sort`/`dir` with cursor coordinates and the shared header/state in server-sorted mode); #1371 has landed the dashboard orders window (requests carry `sort`/`dir` for the server-sorted top 200, live WS updates re-sort over the server window with the shared comparator — comparators match rest §2.9.2 — and the numeric `order_id` tie-break; clearing the sort drops `sort`/`dir` and returns to the default order).

**Interaction and state.** The column-header sort click area is separate from the column-width drag handle, so clicking to sort never starts a resize and dragging a width never sorts. The header shows a visible direction indicator plus `aria-sort`. Sort state is stored per page identity and per user in local storage — it is never sent upstream and never syncs across devices (the same rationale as local column widths); column order and visibility still sync across devices per ADR 0084, but row sorting explicitly does not. While sorting is off, each table keeps its existing default order and paging.

**Comparison semantics.** Numeric columns compare by value; text columns compare by byte order; enum columns compare by their definition order (the order listed in rest §2.9.3 / §2.9.20, the same source as the column metadata; `Unknown` / `unknown` last). The dashboard funds status column is a UI state rather than a server enum and sorts by its state-machine lifecycle order — idle (未启动 / 未登录) → indeterminate → loading (登录中) → done (已登录) → failed (失败). Missing / unavailable values (null fields, `has_data:false` funds rows, `—` / 未知 cells) sort as the smallest value: first ascending, last descending. Time columns sort by **trading day + intra-trading-day second**（交易日 + 交易日内秒）, not by the displayed `HH:MM:SS` string and not by wall-clock seconds: the intra-day key is `(墙钟秒 + 21600) % 86400`. Tables with a trading-day (`date`) column sort by trading day first and then by intra-day second; tables without a date column (dashboard orders, transfers) sort by intra-day second only. The display format of time cells is unchanged.

**Live tables (dashboard positions / orders / funds, WS-driven).** These re-sort in real time as pushed values arrive. Rows whose sort key has not changed do not move — sorting by stable columns such as time / instrument / account / price only updates cell contents as new fills come in; rows whose sort key changed move to their new place immediately. Equal values use a stable tie-break: orders `order_id`, trades `account_id` + `exchange_id` + `trade_id`, positions `account|instrument|direction` (the dashboard positions table may use the merged `account|instrument` key), funds `account_id`, transfers fall back to the existing default order / business key (`account_id` + the internal stable business key) when no external key exists (never jitter because a key is missing).

**Cursor-paged tables and full-load tables.** The trading-data orders / trades / transfers tables and the dashboard orders window are sorted on the server: the TD list endpoints take optional `sort` (a column-name whitelist) and `dir` (`asc|desc`), with the existing data-browser conventions (the rest contract carries the exact parameters and cursor coordinate); unknown columns or illegal directions return 400; absent `sort` keeps the current default behaviour; the sort is part of the cursor coordinate so paging neither duplicates nor skips rows. The dashboard orders table shows the server-sorted top 200 — not a sort over the already loaded window. The fully loaded tables (dashboard positions / funds, trading-data positions / funds) sort in browser memory over the loaded rows. All eight tables share one column-header UI and state implementation.

**Dashboard text selection.** Every dashboard panel except 消息 disables text selection (`user-select: none` on its cells and text rows, including the non-table 行情 / 策略 rows); only the 消息 panel keeps selectable, copyable text. Form controls keep normal text editing. This supersedes the earlier allowance for copying dashboard cells (#347).

**Data browser: date ranges and narrow-screen loading.** Columns whose metadata declares `format: date|datetime` get two stacked fields (起始 / 结束) instead of an operator + value pair; an empty end means no bound, both ends form an inclusive closed range (`>=` / `<=`), and a `datetime` end includes the whole UTC day; NA sentinel dates are excluded whenever any bound is set on that column. The UTC hint is no longer a separate visible row: the `datetime` UTC-day semantics are carried by the `YYYY-MM-DD（UTC）` placeholder and each input's `title` / `aria-label` (including end includes the whole UTC day). Every filter control (dropdown, single-value input, date input) is 24px high; only the two inputs inside a horizontal `between` range share width, ordinary single-value inputs no longer flex-grow, and tables without date columns keep 24px inputs without collapsing (the filter row content lands around 61px high). Narrow screens (`max-width: 1024px` or `max-height: 600px`, the same condition that gives scrolling to the document) switch the virtual list from random row-number positioning to sequential page loading: page-level scrolling, auto-load near the bottom, plus an explicit 加载更多 button with loaded/total count and an end-of-list state.

#### Dashboard positions table width

The dashboard positions table now follows the site-wide column-width rule (see Tables, ADR 0095) and joins column customization (see Dashboard column customization). Its widths are adaptive from column metadata — `clamp(ceil(max(header + extraHeaderWidth, widest loaded cell, explicit minWidth) + padding), 64, 640px)` (column `kind` does not affect width) — with drag/keyboard overrides (64–1200px, remembered locally) and double-click / 「重置列宽」 back to adaptive. The old `min-width: 100%` stretch is gone: when the table is narrower than its panel the remaining space stays blank on the right (no filler spacer column is added), and when it is wider the table scrolls horizontally inside the panel with its first two columns kept sticky (see Dashboard three-table column model). Column metadata drives the header, rows, and widths from one source; the 13 adjustable columns and the fixed core columns are defined in Dashboard column customization.

#### Dashboard column customization

The 委托, 资金, and 持仓 dashboard tables join the column-state composable and `TdColumnSettingsDialog` with page ids `dashboard:orders`, `dashboard:funds`, and `dashboard:positions`; with the five trading-data page tables (`trading-data:orders` / `trades` / `positions` / `funds` / `transfers`) they make the eight dense data tables that keep the column-settings dialog and cross-device order/visibility sync. Column order and visibility sync per user across devices; column widths stay local (the sync payload carries only `order`/`visible`, and the server rejects `widths`). Row sorting is separate and explicitly not synced — it stays per user on the local device (see Row sorting). Column definitions are data-driven and drive the header, data rows, and column widths from one source. 恢复默认 executes directly and relies on the existing toast for undo; the dialog also offers 「重置列宽」. Existing row interactions are preserved (order double-click/Enter cancel, status icons, the pending-cancel entry, the 资金 status column).

On `dashboard:positions` the 「详情」 checkbox is removed. Thirteen adjustable columns — 「账户」 plus the 12 long/short position columns (long and short each: total, today, yesterday, frozen, open average price, position average price) — enter the shared dialog for visibility, move up/down, restore defaults, and reset column widths. The default order is the 账户 column first, then the six long columns, then the six short columns. The 12 long/short columns declare `defaultVisible=false` and start hidden; the 账户 column is visible by default (column metadata gains `defaultVisible`, default true; persisted `visible` wins, unknown columns are ignored, no old-data migration). The fixed core columns — 合约代码, 持仓差值, 账户净仓, 策略净仓, and any future dynamic strategy columns — and the admin 「操作」 column do not appear in the dialog and cannot be hidden or reordered as columns (row sorting is separate and the fixed core columns still sort rows — see Row sorting); the fixed core columns still join the shared width engine (see Dashboard three-table column model); the 13 adjustable columns always render after the fixed core columns and before the action column, and their user order applies only within those 13. Before any customization the panel shows only the fixed core columns plus the 账户 column. 「隐藏匹配行」, account filtering, aggregate counts, row double-click/Enter opening the order ticket, the empty-state `colspan` computed from the visible column count with a floor of 1, and the admin action-column rule are preserved: the action column sits last, is hidden on a fine-pointer desktop, and is shown on touch. On `dashboard:orders` the `操作` column participates as an available column when it appears dynamically under `canCancel`; the 交易数据页 持仓 tab keeps its own `trading-data:positions` settings unchanged; since the 资金 table drops its inline action column, its definitions are just the remaining columns. The former adjustable `contract` (orders) / `account` (funds) keys are no longer in the column definition sets, so persisted entries for them are ignored as unknown columns without error while all other saved preferences are preserved. Outside the eight dense data tables, other native tables adopt column widths only — no column-settings dialog.

#### Dashboard three-table column model

The three dashboard tables keep a single 「账户」 column each (no extra account-ID or account-name columns): its value is the account display name, falling back to the account ID when unnamed, and hovering shows the account ID in a `title`; the 委托 table's account cell switches from account ID to the same display name. The first column of every dashboard table keeps the emphasized treatment (500 weight + strongest ink): positions 合约代码, orders 合约, funds 账户. Every other data cell uses 400 weight and one shared text colour (the orders 均价 cell drops its one-off darker exception). Column-width measurement and the truncation check use that actual rendered font: the three fixed core first columns measure at 500 weight (`DASHBOARD_CORE_COLUMN_CELL_FONT`), while every other dashboard cell measures at 400 weight (the 账户 `title` continues to show the account ID per the rule above). Semantic styles stay: header weight, rise/fall buy/sell colours, position-diff rise/fall colour, warning colour, status chips, and the muted treatments for offline / cancelled / rejected / unknown / placeholder / synthetic rows.

The positions table freezes its first two columns — 合约代码 and 持仓差值. The second column's `left` offset tracks the first column's current rendered width (updated as adaptive measurement or a drag override changes it; never a hard-coded pixel value); both frozen columns use an opaque ground, and the `thead` row stacks above the frozen data cells (header row > frozen td, frozen header cells highest within the header context) so vertical scrolling never lets frozen data rows cover the header. The mismatch icon stays in the 持仓差值 cell (now the built-in `warning-fill` solid warning triangle, 12px, kept to the left of the diff text, warning colour kept); the diff's rise/fall colour, warning colour, `title`, and `data-test` / aria semantics stay.

The 委托 table's 合约 column and the 资金 table's 账户 column are fixed core first columns: not in the column-settings dialog, not hideable or reorderable, and frozen; the 委托 status icon remains in the 合约 cell; the remaining adjustable columns of 委托 and 资金 no longer dynamically freeze a first column. All fixed core columns (positions 合约代码 / 持仓差值 / 账户净仓 / 策略净仓, 委托 合约, 资金 账户) join the shared width engine — adaptive 64–640px, ellipsis truncation with `title`, drag/keyboard override 64–1200px, and reset — while still staying out of the column-settings dialog and not hideable / reorderable as columns — row sorting is separate and these fixed core columns still sort rows (see Row sorting); their width overrides live only in local per-user storage and never sync. All three dashboard tables align their horizontal cell padding to 24px (`--spacer-10` ×2), matching the shared engine's default `TableTextCell` inset so a declared column width equals the rendered width and the positions table's second frozen column's `left` offset stays equal to the first column's rendered width. The trading-data five tables keep both 账户名称 and 账户 ID columns at every width (no narrow-screen default hiding of 账户 ID).

#### Dashboard funds header refresh

The 资金 panel header carries a 「刷新全部在线账户」 button on the right. Clicking it walks every online (Ready), refreshable account in the dashboard account scope and calls the existing per-account refresh endpoint `POST /api/td/trading_accounts/{account_id}/refresh`, keeping each account's pending state and 3-second timeout semantics. Offline accounts are skipped; when no account is refreshable the button is disabled with a `title` explaining why. While any account is pending the header button shows a spinning wait state and ignores repeat clicks. Receipts and failure messages reuse the existing 资金 panel behaviour. The inline `操作` column and per-row refresh buttons are removed, and the empty state's `colspan` is adjusted to the remaining columns.

#### Row activation (double-click / Enter)

Position rows open the order ticket prefilled; order rows open the cancel dialog (#556). Four rules, and the third is what keeps the first two honest:

- **One meaning per table.** Double-click on an order row opens the cancel dialog; double-click on a **trade** row does nothing. A trade is a settled fact — the only thing double-clicking it could mean is cancelling the original order, which is exactly the kind of guess that produces the wrong action. The trade row is therefore not focusable and carries no inline action: if there is no action, there must be no affordance suggesting one.
- **Double-click is never the only path — but the path depends on the input modality.** On a fine-pointer desktop the 持仓 and 委托 tables hide the `操作` column; double-click opens the action and `tabindex="0"` + Enter mirrors it for keyboard users, with the row `title` naming the shortcut. On touch-primary devices (`@media (pointer: coarse)`: phone / tablet) those rows keep an explicit inline action button in the `操作` column (admin only, one column list for header and rows) because double-click is not a reliable touch gesture and **long-press is not used as a row-action affordance** — it is undiscoverable and collides with OS callout / context menus. The 资金 table has no `操作` column anymore — refreshing lives in the panel header's 「刷新全部在线账户」 control (see Dashboard funds header refresh); strategy rows keep their existing double-click / Enter console entry (market rows carry no row action).
- **The row is clickable even when the action is not available.** Rows that cannot be cancelled still open the dialog, which explains *why* — settled, cancelled, rejected, unknown status, or an order this platform never placed. A disabled button explains nothing; a row that silently does nothing is worse.
- **Focus ring on rows is inset** (`outline-offset: -2px`), not the global outer ring: rows sit inside `overflow: hidden` scroll containers, so an outer ring is clipped into an open bracket. The ring's colour and width still come from the single global `:focus-visible` rule — only the offset is redeclared. Both rows are pinned in the inset-exception registry in `assets/css/__tests__/focusRing.spec.ts`.

#### Multi-step destructive action: reprice (#557)

The dialog's second action — "cancel and re-report at a new price" — is the one place in the product where a single click starts a sequence of two separate writes to the ledger. The design rules that follow from that:

- **Stage, don't spin.** The sequence has named stages ("正在撤单" → "已撤销，正在按余量重报" → "新单已提交，委托编号 N") rendered as one status line that is replaced in place. A perpetual spinner would hide the fact that there are two distinct steps, each of which can fail on its own.
- **Never say "failed" when the truth is "unknown".** A cancel that times out is a *warning*-coloured line reading 撤单未确认 and nothing else — the platform genuinely does not know whether the order is gone. The same discipline applies to a request that failed *ambiguously* (network drop, 5xx): the frame may already be written, so that line says 账上状态不确定 rather than claiming the old order is still hanging. Only a pre-flight rejection — where the server guarantees nothing was written — earns the definite 撤单未成功，未重报 (the original order is still there at the old price).
- **Each remaining outcome gets its own sentence,** because the book consequence differs each time: 已无未成交余量 (nothing left to re-report), 未重报 with the actual terminal status (the order became a rejection or an unknown status — never call that "filled"), 已撤销、重报失败 (the quantity is on no order at all), 撤单已确认但已错过自动重报 (the cancel did succeed, late — the remainder still needs a manual order), and a rejected *new* order shown with its own order id instead of leaving the panel claiming 新单已提交 forever.
- **The blocking reason is only repeated where it adds something.** Terminal states (settled / cancelled / rejected / unknown / external) already explain themselves in the cancel block, so the reprice block does not restate them — the first step of a reprice *is* a cancel. The one state worth its own sentence is `Submitting`: cancellable, but not yet repricable, because computing a re-report quantity from unreported fills is a guess.
- **The quantity is shown, not inferred.** The input carries a line stating the exact volume to be re-reported (the unfilled remainder, not the original volume). It is the one number a user cannot verify by eye, and getting it wrong is the difference between repricing and doubling a position.

## Do's and Don'ts

### Do:
- **Do** spend colour on state and let chrome stay grey.
- **Do** use `tabular-nums` and a mono face for every changing figure.
- **Do** give every status a text label alongside its colour.
- **Do** keep controls at 8px radius and containers at 12px.
- **Do** pair a status `-surface` ground with its matching `-on-surface` label; the pairs are contrast-tested.
- **Do** separate with a hairline or a tonal step — pick one.
- **Do** specify light and dark together; both are first-class and a token added to one must be added to all three theme blocks.
- **Do** reference tokens (`var(--x)`) for every colour, spacing, and radius value.
- **Do** give anything that floats over dense content its own ground and depth (`--bg-elevated` + `--shadow-overlay`) instead of borrowing the page colour it covers.
- **Do** spend colour only on rise/fall, the five status hues and file-type icons; keep all other chrome — including checked and on control states — neutral ink.

### Don't:
- **Don't** use the brand neutral identity fill for ordinary buttons, switches, or tags — it is identity, not affordance.
- **Don't** flip rise/fall to the Western convention. Red is up.
- **Don't** add an icon or hue to a surface that is merely important; use weight or position.
- **Don't** enlarge type past 32px inside the app shell to signal importance.
- **Don't** animate scale, lift, or bounce on hover — 120ms colour and background transitions only.
- **Don't** add a shadow to something that does not float and cannot be dismissed.
- **Don't** write literal hex, px, or radius values in component code; a lint rule fails the build.
- **Don't** introduce a breakpoint outside the whitelisted five.
- **Don't** use the generic disabled ink on an inverted or coloured ground — use the paired disabled token.
- **Don't** fill a toast with a status `-surface` tint, or force its border to a status hue to mean "won't auto-dismiss" — severity lives in the icon, and duration is not a visual property.
- **Don't** animate a countdown bar in a notification; sustained motion in the periphery is a cost, and one line must not encode two facts.
- **Don't** turn a control's checked or on state green; checked / on is neutral ink.
