# Brief: Kairn brand + landing page

You are designing the brand and the public landing page for **Kairn**, a game engine. Work only inside this folder.

## What Kairn is

Kairn is a C++ engine for realistic first- and third-person open-world games. It is LLM-first: Claude (an AI model)
drives it live through MCP, a protocol for AI tools. Claude looks at rendered frames, edits the world, writes Luau
scripts and test-plays the game. macOS (Metal) works today; Windows (D3D12) is next. It is in development, version 0.1.
The name: a cairn is a stack of stones that marks a trail.

All the facts you need (features, tools, roadmap, docs text) are in `reference_content.html`, an earlier draft the
owner rejected for its look. Reuse its **facts and docs text**, not its design. Do not invent features, numbers,
customers, quotes, prices, download links or a GitHub repo; there is no public download yet.

## Step 1: study the reference

Visit https://www.anthropic.com (home page and one or two inner pages, such as /claude or a news post). Watch how it
moves, not only how it looks: page-load reveals, scroll-triggered animation, hover states, timing and easing,
illustration style, type scale and pairing, whitespace, grid, colour use, button and link styles, how little is on
each screen. Write what you learn to `notes/reference.md` (bullet points, with the timings and easings you observed).

## Step 2: brand

Create an original brand for Kairn that has the same calm, warm, editorial, minimal feel. It must be its own:
- No Anthropic or Claude logos, marks, illustrations, wording, or their proprietary typefaces. Nothing that could make
  a visitor think the page is made by or for Anthropic. Claude may be named only as the AI that drives the engine.
- Fonts: open-licence only (for example from Google Fonts), loaded by `<link>`, with system fallbacks.

Deliverables in `brand/`:
- `palette.md`: 6-9 named colours with hex values and roles (background, text, accent, etc.), checked for WCAG AA
  contrast where text sits on them.
- `logo.svg` (mark + wordmark), `logo-mark.svg` (mark alone, works at 16 px), `favicon.svg`.
- 3-5 illustration assets as SVG in `brand/assets/` in one consistent hand, used on the page (for example: a stone
  cairn, a landscape/terrain contour, a camera or frame, a conversation between a person and the engine).
- `BRAND.md`: one page: the idea behind the mark, type choices, palette, illustration rules, motion rules.

## Step 3: the page

Build `index.html`: the landing page plus the documentation, in one file.
- Minimal, like the reference in spirit: few sections, generous whitespace, large serif-or-sans headline, short copy.
  Suggested landing sections: hero (headline, one sentence, two buttons: "Read the docs", "What's inside"); how Claude
  works with it (a short illustrated exchange); a compact list of what's inside (no more than 8 items); built to be
  replaced (the libraries); roadmap (done / next: Windows); footer.
- Docs: a `#/docs/<page>` hash route in the same file with a sidebar and the docs pages from the reference draft,
  restyled to the brand (keep their content accurate; you may tighten wording).
- Motion: subtle and purposeful, modelled on what you observed (fade/slide reveals on scroll with
  IntersectionObserver, gentle hover states). Respect `prefers-reduced-motion`.
- Responsive down to 375 px wide. Accessible: semantic HTML, alt text, focus styles, AA contrast.
- **Hard constraint:** the host serves a single HTML file and nothing else. So: inline all CSS and JS, inline the SVG
  assets into the HTML (no separate image files, no raster images, no base64 bitmaps). External requests allowed only
  for the Google Fonts stylesheet. Keep `index.html` under 70 KB.

## When you're done

Open `index.html` in a browser, check it at desktop and phone widths, check the console for errors, and fix what you
find. Then reply with: what you built, the palette, the font choices, and anything you were unsure about.
