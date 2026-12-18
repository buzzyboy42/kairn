# Reference study • 14 December 2026

I visited [Home](https://www.anthropic.com/) and [Company](https://www.anthropic.com/company) in Chrome at 1440 × 900. I compared early and settled frames, hovered links and menus, then scrolled in increments. Timings come from running animation and transition events and computed styles. Type sizes are visual estimates.

## Composition

- Home opens with one large, continuous thought across three lines. A bold sans switches to a regular serif at roughly the same 42 px size. One expansive illustration takes up the rest of the first view.
- The warm paper background shows through the gaps. Near-black type carries most of the contrast. The sky uses a printed blue halftone and sharp grid lines. Further down, the announcements sit three across on slightly darker paper with fine rules.
- The header and content share roughly 80 px outside margins. The illustration widens as the page scrolls and the centered wordmark contracts within a persistent header.
- Company splits its opening roughly in half. A tight 54 px sans heading faces a 23 px serif paragraph and compact dark button. About 100 px of space leads into four aligned columns separated by 16 px gutters. A small uppercase label and thin rules organize the row. Photography comes later.
- Navigation links sit in shallow outlined capsules. Main actions use a solid ink fill, light type and smaller corner radii. Neither takes up much of the canvas.

## Motion

- The home header was visible first, with room reserved for the heading and art. The sky layer faded in over 1.4 s with ease-in-out. The cloud strip drifted over 108.333 s in steps(2167), with a pause control. The heading had a 300 ms color transition defined. I could not isolate a separate entrance duration for the type.
- Scrolling into the main image triggered a 633 ms ease transform on the logo wrapper. I saw no repeated timed entrance on the following rows on either page. The expanding picture tracked scrolling, so I would avoid assigning it a fixed duration.
- The news link and main action used 200 ms ease-in-out for surface, ink and shadow changes. The dropdown trigger used 150 ms ease-in-out, its chevron 150 ms ease-out and its popup 150 ms ease for opacity and transform. The controls stayed in place.
- For Kairn, keep the text readable immediately and give the illustration the longer entrance. Use a small one-time rise on section entry, keep hover feedback under 200 ms and remove motion for readers who prefer it. These are design choices for Kairn.
