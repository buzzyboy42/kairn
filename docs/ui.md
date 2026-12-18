# Game UI: HUDs, menus and on-screen text

Game UI is written as documents: RML (HTML-like markup) and RCSS (CSS-like styles) files in the project, drawn by
RmlUi over the game. Luau fills them with data and reacts to their buttons. Documents hot-reload when saved, and
`look` shows them. This is the player's UI. The editor (Tab) is separate.

## A document

`ui/hud.rml` in the project:

```html
<rml>
<head>
	<link type="text/rcss" href="hud.rcss"/>
</head>
<body data-model="hud">
	<div id="speed" data-if="driving">{{speed}} km/h</div>
	<div class="bar"><div class="fill" data-style-width="health + '%'"></div></div>
	<button data-event-click="respawn()">Respawn</button>
</body>
</rml>
```

and in `scripts/main.luau`:

```lua
ui.model("hud", {speed = 0, driving = false, health = 100, respawn = function() ... end})
local hud = ui.open("ui/hud.rml")
function update(dt)
    ui.set("hud", {speed = 42, driving = true})
end
```

- The markup is like HTML: `div`, `span`, `p`, `h1`-`h3`, `img`, `button`, `input` (text, range, checkbox, radio),
  `select`, `table`, `textarea`. The styles are like CSS:
  - positioning: `position: absolute`, flexbox, `margin: auto`;
  - looks: `border-radius`, `box-shadow`, `opacity`;
  - backgrounds: `decorator: linear-gradient(...)`, also `radial-gradient` and `conic-gradient`;
  - motion: `transform`, `transition`, `@keyframes` animations;
  - text: `font-effect: shadow(...)` or `outline(...)`.

  Differences from CSS are listed under Limits below.
- Use `dp` for sizes. 1dp is one pixel at 1080 rows of window height, so a layout keeps its proportions in any
  window. `%`, `em`, `vw` and `vh` work too.
- Every document gets the engine's base stylesheet (`data/ui/base.rcss`) first. It sets block elements, the Lato
  font at 20dp in light grey, and dark translucent buttons, sliders, checkboxes, text fields and scrollbars. Your
  own styles override it.
- Paths in documents are relative to the document. A leading `/` means the project root (`/ui/common.rcss`).
- Fonts: Lato (regular, bold, italic) is built in. `.ttf` and `.otf` files in the project's `fonts/` or `ui/`
  folders load at start, under their family name (`font-family: "My Font"`).
- Images: `<img src="icons/heart.png"/>` or `decorator: image(icons/heart.png)`. PNG, JPG, TGA and BMP work.

## Data models

A model is a table of values that documents show and edit. Documents name it with `data-model="name"` on an
element; everything inside can use its values.

- `ui.model(name, table)` makes it.
  - Values can be numbers, strings, booleans, lists and nested tables.
  - Functions in the table become event handlers for `data-event-*` attributes.
  - Make the model before opening the documents that use it, and declare every value up front.
- `ui.set(name, {key = value, ...})` changes values. Only the values that actually changed redraw, so setting the
  whole HUD every frame is cheap.
- `ui.get(name)` reads values back. Inputs with `data-value` write to the model.

In the markup:

| Attribute | Example | Meaning |
|---|---|---|
| `{{expr}}` | `{{speed}} km/h`, `{{volume * 100 \| format(0)}}%` | text |
| `data-if` | `data-if="driving"` | shown only when true (`data-visible` keeps its space) |
| `data-for` | `<li data-for="item : items">{{item.name}}</li>` | repeat per list entry (`it_index` is the position) |
| `data-style-<prop>` | `data-style-width="health + '%'"` | a style property from an expression |
| `data-class-<name>` | `data-class-low="health < 30"` | toggle a class |
| `data-attr-<name>` | `data-attr-src="icon"` | an attribute |
| `data-value` | `<input type="range" data-value="volume"/>` | two-way: the control edits the model |
| `data-checked` | `<input type="checkbox" data-checked="subtitles"/>` | two-way for checkboxes and radios |
| `data-event-<event>` | `data-event-click="resume()"`, `data-event-change="set_volume(ev.value)"` | call a model function or assign (`count = count + 1`) |

Expressions have arithmetic, comparisons, `&&`, `||`, `!`, `a ? b : c`, strings in `'single quotes'`, and
transforms: `| format(1)` for one decimal, `| to_upper`, `| round`.

Gotcha: when a control has both `data-value` and `data-event-change`, the handler runs **before** the model
updates. Pass the event's own value, `set_volume(ev.value)`, not `set_volume(volume)`. `ev.value` is text, so use
`tonumber` in Luau.

## Documents

- `ui.open(path, {show = true, modal = false, input = modal}) -> id`:
  - Opening a path that is already open returns its id.
  - `modal = true` is for menus:
    - the document owns the mouse and keyboard;
    - the cursor shows (the mouse is released);
    - the game's input actions read 0;
    - the first `autofocus` element gets keyboard focus.

    When the last modal document hides, the mouse is captured again for play.
  - `input = false` (the default for non-modal documents) is for HUDs: clicks pass through to the game. Set
    `pointer-events: auto` on a child to make just that part clickable.
- `ui.show(id, opts?)`, `ui.hide(id)`, `ui.close(id)`.
- `ui.on(id, selector, event, fn)`: `fn(ev)` runs when `event` happens on an element matching `selector`, now or
  added later. `ev` has `type`, `id` (the matched element), `target`, and when they apply `value`, `key`
  (`"escape"`, `"return"`, `"a"`, ...), `x`, `y`, `button`. Events: `click`, `dblclick`, `mouseover`, `mouseout`,
  `mousedown`, `mouseup`, `change`, `submit`, `focus`, `blur`, `keydown`, `keyup`, `animationend`,
  `transitionend`.
- `ui.element(id, selector, set?) -> {tag, id, text, value, visible, x, y, width, height} | nil` reads the first
  element matching `selector`. `set` changes it:
  - `text` (escaped) or `rml` (markup);
  - `class = {name = true|false}`, `style = {prop = "value" | nil}`, `attr = {name = value | nil}`;
  - `value` (form controls: fires `change` as a user would);
  - `focus = true`, or `click = true` (runs click handlers and `data-event-click`, as a real click would).
- `ui.state()` lists documents, models, the hovered and focused elements, and the cost.
- When `main.luau` reloads, its documents, models and handlers are removed first, then the script makes them again.
  A reload never doubles the HUD.

## A pause menu

```lua
ui.model("menu", {volume = 1, resume = function() ui.hide(menu); engine.pause(false) end,
                  quit = function() engine.quit() end})
menu = ui.open("ui/menu.rml", {show = false, modal = true})
ui.on(menu, "body", "keydown", function(ev) if ev.key == "escape" then ui.hide(menu); engine.pause(false) end end)

function update(dt)
    if input.pressed("menu") then ui.show(menu); engine.pause(true) end -- Esc / gamepad Start
end
```

`engine.pause(true)` stops game time; `update` no longer runs, but documents keep animating and taking input.
So close the menu from its own events (a button, or `keydown` on the body), not from `update`.

## The map image

`<img src="#map"/>` is a generated top-down map of the terrain:
- north-up (-z is up), with hill shading, water, roads and the buildings in loaded cells;
- 1024 pixels across;
- made on first use, and again when the terrain changes.

`ui.map() -> {x, z, size, pixels}` says where it lies: world `x, z` at its top-left corner and `size` meters across.
For a minimap, put the image in a box with `overflow: hidden` and slide it under the player:

```lua
local m, p = ui.map(), world.pos("player")
local s = 230 / 320 -- a 230dp box showing 320 m
ui.set("hud", {map_size = m.size * s, map_left = 115 - (p[1] - m.x) * s, map_top = 115 - (p[3] - m.z) * s})
```

openworld's `ui/hud.rml` has the full version, with a heading marker (`data-style-transform="'rotate(' + heading +
'deg)'"`).

## Checking UI (for Claude)

- `look` draws the UI over the shot (`"ui": false` leaves it out). The layout scales to the shot's size.
- `status` has a `ui` line: documents (which are shown), models, draws, vertices, CPU ms, and whether a modal
  document has the game's input.
- Drive a menu without the mouse: open it with `play {"input": [{"for": 0.2, "menu": 1}]}`, then use
  `ui.element(id, "#resume", {click = true})` or `ui.element(id, "input.range", {value = 0.4})` in `run`, and read
  the results with `ui.get(model)` and `ui.state()`.

## Cost

About 0.05-0.1 ms of CPU per frame for the openworld HUD (17 draws, about 360 vertices). The GPU pass is below
measurement noise (under 0.05 ms). Nothing is laid out again unless a value or the window size changed.

## Limits

- Clipping with rounded corners or transforms (`overflow: hidden` on a `border-radius` box) clips to the
  rectangle, so content shows in the corners. Plain rectangular clipping is exact.
- No CSS filters (`filter: blur()`, `backdrop-filter`) or `mask-image`; gradients are the only shader decorators.
- RCSS is not full CSS: no CSS grid; `display` is block, inline, inline-block, flex, table, or none. There are no
  default element styles beyond `base.rcss`.
- Text is shaped left to right without complex scripts (no Arabic or Indic shaping).
- `#map` doesn't show entities, and only shows buildings in cells loaded when it was made.

Code: `engine/ui/ui.cpp` (RmlUi setup, documents, models, events, input), `engine/ui/map.cpp` (`#map`),
`engine/render/game_ui_draw.cpp` + `shaders/game_ui.slang` (drawing), `data/ui/base.rcss`, `data/fonts/` (Lato,
SIL Open Font License). Only engine/ui includes RmlUi.
