# FastControl Design System

This file governs every FastControl surface: the web client in `web/`, the Android shell and its Live Screen, and any Mac window that ships with the host.

## Chosen System And Rationale

FastControl uses **Apple HIG with Material Design 3**. It is a personal, phone-first product with a native Android shell and a Mac host, so size classes, safe areas, and touch ergonomics drive the layout. No other system's spacing, grid, or breakpoints may be mixed in.

The palette is neutral gray with ink as the only action color. The typeface is Ubuntu on every surface, bundled so the app works offline.

## Grid, Shell, And Breakpoints

| Window Width | Behavior |
|---|---|
| Below 600 | One pane, 16 outer margin |
| 600 to 839 | One pane, 24 outer margin |
| 840 to 1199 | Home and Control Panel use two columns: fluid main and 360 side |
| 1200 and up | Home and Control Panel use three columns: 240 computers, fluid main, 360 side |

- Reading, Project, Thread, and Swarm views cap at 760 and center. Home and Control Panel widen to fill the window.
- Column gap and outer margin are 24 from 840 up.
- Reference sizes for review are 360x800, 390x844, and 1440x900.
- Two older component breakpoints stay until those screens are redesigned: 620 for the Usage columns, and 680 height for the agent picker.

## Design Tokens

### Spacing

| Web | Compose | Value | Use |
|---|---|---|---|
| `4px` | `FcSpace.S1` | 4 | Icon to label |
| `8px` | `FcSpace.S2` | 8 | Between sibling controls |
| `12px` | `FcSpace.S3` | 12 | Inside rows and cards |
| `16px` | `FcSpace.S4` | 16 | Compact page margin, group padding |
| `24px` | `FcSpace.S6` | 24 | Between sections |
| `32px` | `FcSpace.S8` | 32 | Between unrelated blocks |
| `48px` | `FcSpace.S12` | 48 | Empty states |

`2px` is allowed only to pair two lines of text optically. No other value may appear in a margin, padding, or gap.

### Radii

| Web | Compose | Value | Use |
|---|---|---|---|
| `--r-sm` | `FcRadius.Sm` | 8 | Keys, chips, code, tabs |
| `--r-md` | `FcRadius.Md` | 12 | Buttons, inputs, popovers |
| `--r-lg` | `FcRadius.Lg` | 16 | Groups, sheets, composer |
| `--r-full` | `FcRadius.Full` | 999 | Icon buttons, switches, floating bars, meters |

A 16px checkbox uses 4 so it cannot be mistaken for a radio button.

### Type

| Role | Web | Compose | Size And Line | Weight |
|---|---|---|---|---|
| Title | `--t-title` | `FcType.Title` | 18/24 | 700 |
| Reading | `--t-read` | `FcType.Reading` | 16/24 | 400 or 500 |
| Body | `--t-body` | `FcType.Body` | 14/20 | 400 or 500 |
| Meta | `--t-meta` | `FcType.Meta` | 12/16 | 400 or 500 |

- A view uses at most three of these. Text the user types is Reading and does not count toward the three.
- Ubuntu ships 400, 500, and 700. Never request 600 or 650.
- Ubuntu Mono is for addresses, commands, IDs, key legends, frame rate, and latency.
- The Intelligence slider label is the one display size, and it appears alone over a scrim.

### Color

| Token | Light | Dark | Meaning |
|---|---|---|---|
| `bg` | `#fafafa` | `#0a0a0a` | Page |
| `surface` | `#f1f1f1` | `#131313` | Groups and sheets |
| `raised` | `#e8e8e8` | `#1b1b1b` | Controls on a surface |
| `high` | `#dddddd` | `#262626` | Pressed, selected, meter track |
| `line` | `#e4e4e4` | `#1f1f1f` | One hairline |
| `ink` | `#0f0f0f` | `#ededed` | Text, primary fill, latched keys |
| `muted` | `#5c5c5c` | `#a1a1a1` | Secondary text and icons |
| `faint` | `#6e6e6e` | `#8a8a8a` | Timestamps and counts |
| `live` | `#17774a` | `#5bcf95` | Active right now |
| `warn` | `#8f5a06` | `#e9b04f` | Waiting on you, connecting, reconnecting |
| `error` | `#b8323d` | `#ff6b78` | Failed or offline |

- Live Screen always uses the dark column on a `#000000` canvas, in both themes.
- Amber means the user can act or is waiting. Red means something failed. Green means work is happening now, never "connected" or "done and healthy".
- The eight swarm member colors and the diff add and remove colors identify data. They are not status colors.

### Elevation And Borders

There are no shadows, glows, or gradients. A floating surface gets one `line` hairline. Groups are a flat `surface` fill with no border, and rows inside them are split by one hairline.

Cursor Highlight is the only glow. It is drawn on the video to locate the pointer, and the user can turn it off.

### Sizes

- Web targets are at least 44x44. Android targets are at least 48x48.
- A control that looks smaller than its target expands its hit area.
- Rows are 56 tall, primary buttons are 56 when full width and 48 otherwise, and switches are 52x32.

## Motion

| Use | Duration | Curve |
|---|---|---|
| Press | 100ms | `0.2, 0, 0, 1` |
| Page change, 24 shared X axis | 240ms: out 0 to 80, in 80 to 240 | Out `0.3, 0, 0.8, 0.15`, in `0.05, 0.7, 0.1, 1` |
| Sheet | 240ms in, 160ms out | Same pair |
| Enter Live Screen, 30 X axis | 300ms: out 0 to 90, in 90 to 300 | Same pair |
| Return from Live Screen | 240ms: out 0 to 90, in 90 to 240 | Same pair |
| Cancelled back drag, bar settle | Spring | Damping 1.0, stiffness 700 |

- Motion answers an action. Nothing animates on its own except work that is live right now.
- Reduced motion, or an Android animator scale of 0, makes every change instant.
- Never fade, scale, or slide the video `SurfaceView`. Move the poster and shade above it.
- While Live Screen covers the web view, looping animations and polling pause, and sockets stay open.

## Components

- **Home Top Bar:** Computer switcher on the left (`m5p` or `All Computers`) opening a computer picker sheet; on the right, a high-contrast Screen button beside Search and Settings. When ready on Android, the Screen button is the single filled primary button on Home (`--act` on `--act-ink`, 44px minimum target, crisp monitor icon and label, zero glow or gradient). When Screen Recording or Accessibility permission is missing, it shifts to a neutral raised surface with an amber dot and opens Control Panel. When the target Mac is offline or connecting, it shows Reconnect or Connecting with the matching status dot. It hides on desktop browsers and legacy hosts without screen capability. In `All Computers` mode, it targets the last-selected Mac in one tap.
- **Home Body And Filter:** Running appears first across all providers (Antigravity swarms with a live green dot and `Swarm, N Working`, Codex, Claude Code, and Grok), Needs You first, then newest, ignoring the agent filter. Recent appears next with a right-aligned `All Agents` filter in its section header (persisted independently of active chat provider). Projects appear below Recent, capped at three with Show All. Section headings carry no vanity counts.
- **Home Thumb Dock:** One compact 56px row on mobile and tablet widths with Voice Call, Dictate, Controls, and New Chat as neutral raised keys while the top Screen button is filled primary. On browsers and legacy hosts without voice or screen capability, Voice Call and Dictate hide and New Chat becomes the single filled primary button.
- **Buttons:** one filled primary per view. Each label names the action, such as Open Live Screen or New Chat.
- **Booleans:** always a switch, and the whole row toggles it.
- **Choices:** a segmented control for two or three short options, and a select for longer lists.
- **Rows that navigate:** the whole row is the target, with a trailing chevron visible before hover.
- **Badges:** only for Needs You, Failed, Offline, Connecting, and Reconnecting.
- **Live dots:** only on something running right now.
- **Loading:** one skeleton with the final row heights. Never show an empty state first.
- **Dialogs:** never stack them. Use an inline popover, a page, or an undo toast.

## Copy

- Title Case for headings, labels, and buttons. Sentence case for full sentences.
- One term per concept: Live Screen, Voice Call, Dictate, Control Panel, Computer.
- No sublabels that restate the label. Extra detail goes in a tooltip.
- No em or en dashes, ellipses, middle dots, or pipes between words.

## Prohibitions

1. Raw font sizes, radii, or spacing outside the tables above.
2. Values taken from another design system.
3. Nested borders, colored accent stripes, gradients, shadows, and decorative icons.
4. Emoji or sparkle icons.
5. Vanity counts, greetings, and invented numbers.
6. Nested modals and browser `confirm()` dialogs.

## Review

Render 360x800, 390x844, and 1440x900 in light and dark, plus 1.3 font scale. Check horizontal overflow, target sizes, font sizes per view, layout shift, and contrast before calling a change done.
