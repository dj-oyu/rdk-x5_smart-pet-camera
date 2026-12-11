import { expect, test } from "bun:test";
import { evaluate } from "./metrics";
import { extractFeatures, combinedPrediction } from "./features";
test("no-cat and two-cat truth remain distinct from missing answers", () => {
  const m = evaluate([
    { truth: "false_positive", prediction: "no_cat" },
    { truth: "both", prediction: "mike" },
    { truth: "mike", prediction: "error" },
    { truth: "chatora", prediction: "unknown" },
  ]);
  expect(m).toMatchObject({
    total: 4,
    answered: 3,
    errors: 1,
    correct: 1,
    noCatCorrect: 1,
    both: 1,
    bothPartial: 1,
    catUnknown: 1,
  });
});
test("features distinguish brightness coverage from connected area", () => {
  const f = extractFeatures(
    new Uint8ClampedArray([
      255, 255, 255, 255, 0, 0, 0, 255, 0, 0, 0, 255, 255, 255, 255, 255,
    ]),
    2,
    2,
    160,
  );
  expect(f.brightRatio).toBe(0.5);
  expect(f.largestBrightRatio).toBe(0.25);
  expect(combinedPrediction(f, 40, 20, 30)).toBe("chatora");
  expect(combinedPrediction(f, 40, 20, 20)).toBe("mike");
});
