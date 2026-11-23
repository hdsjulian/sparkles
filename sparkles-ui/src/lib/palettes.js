// The drift's palettes, also the mic shimmer's: FastLED hue and saturation, dim
// end first. The same list, in the same order, is in the firmware (LedHandler.cpp)
// and on the pi (serial_bridge.py); a change goes in all three, new ones at the end.
export const PALETTES = [
  { name: 'Ember',     stops: [[21, 255], [14, 128], [7, 0]] },
  { name: 'Dusk',      stops: [[200, 220], [240, 170], [20, 90]] },
  { name: 'Moonlight', stops: [[160, 255], [172, 150], [150, 35]] },
  { name: 'Sea glass', stops: [[128, 255], [112, 170], [96, 60]] },
  { name: 'Aurora',    stops: [[96, 255], [130, 230], [190, 210]] },
  { name: 'Twilight',  stops: [[176, 255], [208, 200], [240, 140]] },
  { name: 'Fire and ice', stops: [[0, 255], [224, 40], [150, 170]] },
  { name: 'Firefly',   stops: [[32, 255], [56, 240], [76, 190]] },
  { name: 'Moonlit forest', stops: [[96, 255], [128, 200], [160, 60]] },
  { name: 'Campfire',  stops: [[0, 255], [18, 255], [36, 210]] },
];

// FastLED's rainbow hue isn't the CSS wheel: yellow sits at 64, not 43
export function fastledCss(h, s) {
  const anchors = [0, 30, 60, 120, 180, 240, 270, 330, 360];
  const i = Math.min(7, Math.floor(h / 32));
  const deg = anchors[i] + (anchors[i + 1] - anchors[i]) * (h - i * 32) / 32;
  const sat = s / 255;
  const f = (n) => {
    const k = (n + deg / 60) % 6;
    return Math.round(255 * (1 - sat * Math.max(0, Math.min(k, 4 - k, 1))));
  };
  return `rgb(${f(5)}, ${f(3)}, ${f(1)})`;
}

export function paletteAt(stops, along) {
  const x = along * 2;
  const i = x >= 1 ? 1 : 0;
  const t = x - i;
  let dh = stops[i + 1][0] - stops[i][0];
  if (dh > 128) dh -= 256; else if (dh < -128) dh += 256;
  const h = ((stops[i][0] + Math.round(dh * t)) % 256 + 256) % 256;
  return fastledCss(h, stops[i][1] + (stops[i + 1][1] - stops[i][1]) * t);
}

export const gradient = (stops) =>
  `linear-gradient(to right, ${[0, 0.125, 0.25, 0.375, 0.5, 0.625, 0.75, 0.875, 1].map(a => paletteAt(stops, a)).join(', ')})`;
