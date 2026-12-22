# Curves

Open **Adjust ▸ Curves** for two ways to shape tone by hand: draw a **Curve**, or move the **Tone regions**.

## Curves

One graph for five curves. A dot beside a name marks a curve that is not straight. Looking at a curve changes nothing; drawing on it does.

- **Luma** works on the finished picture, after Contrast or a print stock. It changes brightness alone: each colour keeps its hue and saturation, and one that would leave the range of the picture eases towards grey instead of clipping. Both scales run from 0 to 255.
- **RGB**, **R**, **G** and **B** work on the scene's light, before Contrast, with mid grey at the centre. A photo has either one RGB curve or three separate ones. Drawing on R, G or B starts from the RGB curve and gives each colour its own; drawing on RGB afterwards replaces the three with one. Undo brings them back.

Luma adds to the others, so it can be combined with either. The heading names the curve in view, and its dot, **↺** and ⋯ menu act on Luma, or on RGB, R, G and B together.

Click to add a point, drag it, right-click a point to remove it. The list under the graph sets how the line runs between points for RGB, R, G and B. Behind the curve sits the histogram of the picture as that curve receives it. The **↺** beside the names straightens the curve shown and leaves the others.

## Tone regions

Four sliders that nudge the lightness curve in bands: **Highlights**, **Lights**, **Darks** and **Shadows**. Drag a row to lift or lower that band; the bands blend into each other. They work on the finished picture's lightness and leave its hues where they are.

The ellipsis on either heading copies, pastes or saves that curve as a preset.

## Lab colour curves

The curves for Lab's two colour axes are part of **Lab colour**, under Colour: open it and choose **Show curves**. They share the engine's Lab tone curve with **Tone regions**, so that heading's eye and ⋯ menu cover both; while Lab colour is in use, Tone regions act on lightness alone.

## RGB levels

Enable **RGB levels** in **Adjust ▸ Customise tools**, then open its heading. Set black point, midpoint and white point, linked for all RGB channels or separately for red, green and blue. Points stay ordered; moving a point stops before its neighbour. These settings support the same copy, paste, reset and preset actions as other adjustments.
