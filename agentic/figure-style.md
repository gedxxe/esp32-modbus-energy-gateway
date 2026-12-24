# Figure style

For every agent that draws a figure in the documents, a report or slides of this project. The owner chose this style on 24 December 2026 and wants it for all future figures. The reference is the map of the memory heap in the manual of the Client firmware.

It looks like a figure in an IEEE paper: Times text, white background, thin black lines. Nothing decorates.

## Tool

- The library `figures.py` draws the SVG files. Its bytes are the same in all three repositories. A generator script calls it and writes the numbers of the captions in reading order.
- Never edit an SVG by hand. Change the script, run it, and commit both.
- Values come from the source code or from a stored measurement. Nobody types them into the script. What was not measured is drawn as unknown.

## Look

- Text: Times, 17 px in boxes, 15 px for second lines, 19 px in the caption. Names bold, variables italic, real subscripts and superscripts. Large numbers as 1.23 × 10⁴ B, a space before each unit.
- Lines: ink `#111111`, second text `#4d4d4d`, axes and rules `#8a8a8a`, paper `#ffffff`. Width 1 to 1.1 px.
- Size: 1200 px wide for a full page, 700 px for one column.
- Caption below: `Fig. N.` and one or two sentences that say what the reader should see.
- No shadow, gradient, rounded card, icon, logo, badge or 3D. No dark version.

## Colours

Fill and line always go together. One colour has one meaning in the whole document, and a legend or a direct label names it.

| Group | Fill | Line |
| --- | --- | --- |
| Blue | `#d6e6fa` | `#1f64b5` |
| Orange | `#fcdfd0` | `#b9501c` |
| Green | `#cdeedd` | `#12784f` |
| Grey | `#e9e9ec` | `#5b5b66` |
| Sand | `#f5f0df` | `#7a6a2f` |
| Unknown | `#ffffff` | `#777777` |

Blue, orange and green stay apart for colour-blind readers. Hatches keep the groups apart in a black and white print.

## Before you commit

1. The library stops when a text leaves its box, covers another text or a line. Do not switch that check off.
2. Open the picture at full size and at the width of a phone. Look for crossing lines, uneven spacing and empty areas.
3. Compare each fact with the code of today.
4. Ask whether the picture explains more than a sentence. If not, leave it out.
