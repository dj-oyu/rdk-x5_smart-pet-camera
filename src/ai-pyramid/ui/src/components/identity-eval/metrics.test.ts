import { expect, test } from "bun:test";
import { evaluate } from "./metrics";

test("separates cat identity, no-cat false names, uncertain answers and failures", () => {
  expect(evaluate([
    {truth:"mike", prediction:"mike"}, {truth:"mike", prediction:"chatora"},
    {truth:"chatora", prediction:"no_cat"}, {truth:"chatora", prediction:"unknown"},
    {truth:"false_positive", prediction:"no_cat"}, {truth:"false_positive", prediction:"mike"},
    {truth:"false_positive", prediction:"unknown"}, {truth:"false_positive", prediction:"error"},
  ])).toEqual({total:8, answered:7, errors:1, correct:2, unknown:2, cats:4, catCorrect:1, catMisidentified:1, catRejected:1, catUnknown:1, negatives:3, noCatCorrect:1, falseNames:1, negativeUnknown:1, both:0, bothCorrect:0, bothPartial:0});
});
test("scores two cats in one box and counts a single cat as a partial miss", () => {
  const m = evaluate([
    {truth:"both", prediction:"both"}, {truth:"both", prediction:"mike"},
    {truth:"mike", prediction:"both"}, {truth:"false_positive", prediction:"both"},
  ]);
  expect([m.correct, m.both, m.bothCorrect, m.bothPartial, m.catMisidentified, m.falseNames]).toEqual([1, 2, 1, 1, 2, 1]);
});
