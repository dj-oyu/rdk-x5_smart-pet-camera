export type Truth = "mike" | "chatora" | "both" | "false_positive";
export type Prediction = "mike" | "chatora" | "both" | "no_cat" | "unknown" | "error";
export type Evaluation = { truth: Truth; prediction: Prediction };

export function evaluate(rows: Evaluation[]) {
  const answered = rows.filter(r => r.prediction !== "error");
  const cats = answered.filter(r => r.truth !== "false_positive");
  const negatives = answered.filter(r => r.truth === "false_positive");
  const correct = answered.filter(r => r.truth === "false_positive" ? r.prediction === "no_cat" : r.truth === r.prediction).length;
  return {
    total: rows.length,
    answered: answered.length,
    errors: rows.length - answered.length,
    correct,
    unknown: answered.filter(r => r.prediction === "unknown").length,
    cats: cats.length,
    catCorrect: cats.filter(r => r.prediction === r.truth).length,
    catMisidentified: cats.filter(r => (r.prediction === "mike" || r.prediction === "chatora" || r.prediction === "both") && r.prediction !== r.truth).length,
    catRejected: cats.filter(r => r.prediction === "no_cat").length,
    catUnknown: cats.filter(r => r.prediction === "unknown").length,
    negatives: negatives.length,
    noCatCorrect: negatives.filter(r => r.prediction === "no_cat").length,
    falseNames: negatives.filter(r => r.prediction === "mike" || r.prediction === "chatora" || r.prediction === "both").length,
    negativeUnknown: negatives.filter(r => r.prediction === "unknown").length,
    both: cats.filter(r => r.truth === "both").length,
    bothCorrect: cats.filter(r => r.truth === "both" && r.prediction === "both").length,
    bothPartial: cats.filter(r => r.truth === "both" && (r.prediction === "mike" || r.prediction === "chatora")).length,
  };
}
