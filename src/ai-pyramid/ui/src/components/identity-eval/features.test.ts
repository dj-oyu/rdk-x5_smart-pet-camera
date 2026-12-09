import { expect, test } from "bun:test";
import { extractFeatures, combinedPrediction } from "./features";
function gray(values: number[]): Uint8ClampedArray { return new Uint8ClampedArray(values.flatMap(v => [v, v, v, 255])); }
test("computes brightness, standard deviation, and four-connected largest region", () => {
  const f = extractFeatures(gray([255, 255, 0, 0, 0, 0, 0, 255, 0]), 3, 3, 160);
  expect(f.brightRatio).toBeCloseTo(1 / 3);
  expect(f.largestBrightRatio).toBeCloseTo(2 / 9);
  expect(f.luminanceStd).toBeCloseTo(Math.sqrt(2) * 85);
  expect(combinedPrediction(f, 20, 50, 20)).toBe("mike");
  expect(combinedPrediction(f, 20, 50, 30)).toBe("chatora");
});
test("uniform dark and white crops have no contrast", () => {
  const dark = extractFeatures(gray([0, 0, 0, 0]), 2, 2, 160);
  const white = extractFeatures(gray([255, 255, 255, 255]), 2, 2, 160);
  expect(dark).toEqual({brightRatio: 0, luminanceStd: 0, largestBrightRatio: 0});
  expect(white.brightRatio).toBe(1);
  expect(white.largestBrightRatio).toBe(1);
  expect(white.luminanceStd).toBeCloseTo(0);
  expect(combinedPrediction(white, 20, 20, 5)).toBe("chatora");
});
