import type { Prediction } from "./metrics";

export type Features = { brightRatio: number; luminanceStd: number; largestBrightRatio: number };

/** Bright regions use four-connected pixels; both ratios are relative to the whole crop. */
export function extractFeatures(pixels: Uint8ClampedArray, width: number, height: number, cutoff: number): Features {
  const n = width * height;
  if (n <= 0 || pixels.length !== n * 4) throw new Error("invalid image dimensions");
  const bright = new Uint8Array(n);
  let total = 0, squares = 0, count = 0;
  for (let i = 0; i < n; i++) {
    const y = 0.299 * pixels[i * 4] + 0.587 * pixels[i * 4 + 1] + 0.114 * pixels[i * 4 + 2];
    total += y; squares += y * y;
    if (y >= cutoff) { bright[i] = 1; count++; }
  }
  let largest = 0;
  const queue = new Int32Array(n);
  for (let i = 0; i < n; i++) {
    if (!bright[i]) continue;
    let head = 0, tail = 0;
    queue[tail++] = i; bright[i] = 0;
    while (head < tail) {
      const p = queue[head++], x = p % width, y = Math.floor(p / width);
      const add = (q: number) => { if (bright[q]) { bright[q] = 0; queue[tail++] = q; } };
      if (x > 0) add(p - 1);
      if (x + 1 < width) add(p + 1);
      if (y > 0) add(p - width);
      if (y + 1 < height) add(p + width);
    }
    largest = Math.max(largest, tail);
  }
  return { brightRatio: count / n, luminanceStd: Math.sqrt(Math.max(0, squares / n - (total / n) ** 2)), largestBrightRatio: largest / n };
}

/** Experimental threshold combination; it cannot detect the absence of a cat. */
export function combinedPrediction(f: Features, brightPercent: number, std: number, largestPercent: number): Prediction {
  return f.brightRatio * 100 >= brightPercent && f.luminanceStd >= std && f.largestBrightRatio * 100 >= largestPercent ? "mike" : "chatora";
}
