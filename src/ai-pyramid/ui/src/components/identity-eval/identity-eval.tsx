import { useEffect, useMemo, useState } from "preact/hooks";
import { DEFAULT_QUERY, fetchEvents, fetchDetections, photoUrl, updateDetectionOverride, type Detection, type EventSummary } from "../../lib/api";
import { evaluate, type Prediction, type Truth } from "./metrics";
import { extractFeatures, combinedPrediction } from "./features";

type Label = "mike" | "chatora" | "both" | "false_positive";
type Sample = { event: EventSummary; detection: Detection; image: string; pixels: Uint8ClampedArray; width: number; height: number };
type Decision = { detection_id: number; choice: string | null; confidence: number | null; error: string | null };
const MAX = 10;

async function crop(event: EventSummary, det: Detection): Promise<Sample> {
  const image = new Image();
  image.src = photoUrl(event.source_filename);
  await image.decode();
  const { bbox_x: x, bbox_y: y, bbox_w: w, bbox_h: h } = det;
  if (x < 0 || y < 0 || w <= 0 || h <= 0 || x + w > image.naturalWidth || y + h > image.naturalHeight) throw new Error("invalid bbox");
  const canvas = document.createElement("canvas");
  canvas.width = w; canvas.height = h;
  const ctx = canvas.getContext("2d", { willReadFrequently: true });
  if (!ctx) throw new Error("canvas unavailable");
  ctx.drawImage(image, x, y, w, h, 0, 0, w, h);
  return { event, detection: det, image: canvas.toDataURL("image/jpeg", 0.9), pixels: ctx.getImageData(0, 0, w, h).data, width: w, height: h };
}
function label(value: string | null | undefined): string { return value === "mike" ? "三毛" : value === "chatora" ? "茶トラ" : value === "both" ? "三毛と茶トラ" : value === "no_cat" ? "猫なし" : "判定不能"; }
function summary(samples: Sample[], get: (s: Sample) => Prediction): string {
  const m = evaluate(samples.map(s => ({ truth: s.detection.pet_id_override as Truth, prediction: get(s) })));
  const percent = m.answered ? `${(100 * m.correct / m.answered).toFixed(1)}%` : "—";
  return `全体: 正答 ${m.correct}/${m.answered}（${percent}）、判定不能 ${m.unknown}、エラー ${m.errors}。猫あり ${m.cats}件: 正答 ${m.catCorrect}、個体数・個体の誤り ${m.catMisidentified}、猫なしと誤判定 ${m.catRejected}、判定不能 ${m.catUnknown}。2匹入り ${m.both}件: 両方正答 ${m.bothCorrect}、片方のみ ${m.bothPartial}。猫なし ${m.negatives}件: 猫なしと正答 ${m.noCatCorrect}、猫の名前を誤付与 ${m.falseNames}、判定不能 ${m.negativeUnknown}。`;
}
export function IdentityEval() {
  const [offset, setOffset] = useState(0);
  const [total, setTotal] = useState(0);
  const [samples, setSamples] = useState<Sample[]>([]);
  const [selected, setSelected] = useState<number[]>([]);
  const [results, setResults] = useState<Decision[]>([]);
  const [apiKey, setApiKey] = useState("");
  const [cutoff, setCutoff] = useState(160);
  const [ratio, setRatio] = useState(20);
  const [stdThreshold, setStdThreshold] = useState(25);
  const [areaThreshold, setAreaThreshold] = useState(5);
  const [busy, setBusy] = useState(false);
  const [loading, setLoading] = useState(false);
  const [error, setError] = useState("");
  const features = useMemo(() => new Map(samples.map(s => [s.detection.id, extractFeatures(s.pixels, s.width, s.height, cutoff)])), [samples, cutoff]);
  useEffect(() => {
    let cancelled = false;
    setLoading(true); setError(""); setSamples([]); setSelected([]); setResults([]);
    (async () => {
      const page = await fetchEvents({ ...DEFAULT_QUERY, limit: 20, offset, yoloClasses: ["cat"] });
      const groups = await Promise.all(page.events.map(async event => {
        const detections = await fetchDetections(event.id);
        return Promise.all(detections.filter(d => d.yolo_class === "cat" && d.bbox_w > 0 && d.bbox_h > 0).map(d => crop(event, d).catch(() => null)));
      }));
      if (!cancelled) { setTotal(page.total); setSamples(groups.flat().filter((s): s is Sample => s !== null)); }
    })().catch(e => { if (!cancelled) setError(String(e)); }).finally(() => { if (!cancelled) setLoading(false); });
    return () => { cancelled = true; };
  }, [offset]);
  const labelled = samples.filter(s => s.detection.pet_id_override === "mike" || s.detection.pet_id_override === "chatora" || s.detection.pet_id_override === "both" || s.detection.pet_id_override === "false_positive");
  const chosen = labelled.filter(s => selected.includes(s.detection.id));
  const sharedPanel = (s: Sample) => samples.filter(other => other.event.id === s.event.id && other.detection.panel_index === s.detection.panel_index).length > 1;
  const prediction = (s: Sample): Prediction => features.get(s.detection.id)!.brightRatio * 100 >= ratio ? "mike" : "chatora";
  const combined = (s: Sample): Prediction => combinedPrediction(features.get(s.detection.id)!, ratio, stdThreshold, areaThreshold);
  const decisionFor = (s: Sample) => results.find(r => r.detection_id === s.detection.id);
  async function assign(sample: Sample, value: Label) {
    try {
      await updateDetectionOverride(sample.detection.id, value);
      setSamples(old => old.map(s => s.detection.id === sample.detection.id ? { ...s, detection: { ...s.detection, pet_id_override: value } } : s));
      setResults([]);
    } catch (e) { setError(String(e)); }
  }
  async function runDecisions() {
    if (!chosen.length || busy || !apiKey.trim()) return;
    if (!window.isSecureContext) { setError("API キーの送信には HTTPS が必要です。"); return; }
    const key = apiKey.trim();
    setApiKey("");
    setBusy(true); setError(""); setResults([]);
    try {
      const response = await fetch("/api/identity-eval/decisions", { method: "POST", headers: { "Content-Type": "application/json", "Authorization": `Bearer ${key}` }, body: JSON.stringify({ samples: chosen.map(s => ({ photo_id: s.event.id, detection_id: s.detection.id })) }) });
      if (!response.ok) throw new Error(await response.text());
      setResults(await response.json());
    } catch (e) { setError(String(e)); } finally { setBusy(false); }
  }
  return <main class="identity-eval">
    <header><a href="/app">← アルバム</a><h1>猫の判別を評価</h1><p>「正解」は各検出枠の内容を保存します。1枠に三毛と茶トラが両方いる場合は「2匹とも」を選び、猫が写っていなければ「誤判定」を選びます。写真の個体欄は1匹分のため、2匹入りの枠は個体名の多数決に含めません。</p><p>このページで正解を付けた枠はすべてローカル判定に自動で含まれます。チェックは、有料の Decisions API に送る枠だけを選ぶものです（最大 {MAX} 枠）。</p></header>
    <section class="eval-controls">
      <h2>実験用の明暗・模様判定</h2>
      <p>明るい画素の割合・明暗のばらつき・最大の明るい領域を比較します。3条件をすべて満たせば三毛と判定する仮説で、初期値は未検証です。猫なしは判別できず、猫なし画像に名前を付けた結果は誤答です。ライブ判定の設定は変わりません。</p>
      <label>明るさの基準（0–255） <input type="number" min="0" max="255" value={cutoff} onInput={e => setCutoff(Math.max(0, Math.min(255, Number(e.currentTarget.value))))} /></label>{" "}
      <label>明るい画素の割合（%） <input type="number" min="0" max="100" value={ratio} onInput={e => setRatio(Math.max(0, Math.min(100, Number(e.currentTarget.value))))} /></label>
      {" "}<label>明暗のばらつき（標準偏差） <input type="number" min="0" max="128" value={stdThreshold} onInput={e => setStdThreshold(Math.max(0, Math.min(128, Number(e.currentTarget.value))))} /></label>
      {" "}<label>最大の明るい領域（%） <input type="number" min="0" max="100" value={areaThreshold} onInput={e => setAreaThreshold(Math.max(0, Math.min(100, Number(e.currentTarget.value))))} /></label>
      <p>このページの正解付き {labelled.length} 枠（ローカル判定は全件を自動で評価）</p>
      <p>明るさ判定: {summary(labelled, prediction)}</p>
      <p>明暗・模様判定: {summary(labelled, combined)}</p>
      <p>保存済みの現行判定: {summary(labelled, s => !sharedPanel(s) && (s.detection.pet_class === "mike" || s.detection.pet_class === "chatora") ? s.detection.pet_class : "unknown")}（撮影時の結果。複数の猫枠があるパネルは、各枠に対応した結果か確認できないため判定不能として扱います）</p>
      <p>Decisions に送る枠: {chosen.length} / {MAX}</p>
      <button type="button" disabled={busy || !labelled.length} onClick={() => { setSelected(labelled.slice(0, MAX).map(s => s.detection.id)); setResults([]); }}>正解付きの先頭 {MAX} 枠を選ぶ</button>{" "}
      <button type="button" disabled={busy || !chosen.length} onClick={() => { setSelected([]); setResults([]); }}>選択を解除</button>
      <label>OpenAI API キー（実行ごとに入力） <input type="password" value={apiKey} autoComplete="off" spellcheck={false} disabled={busy} onInput={e => setApiKey(e.currentTarget.value)} /></label>{" "}
      <button type="button" disabled={!chosen.length || busy || !apiKey.trim()} onClick={runDecisions}>{busy ? "Decisions 実行中…" : `Decisions API で ${chosen.length} 枚を評価`}</button>
      <p>キーは実行時に消去し、画面にもサーバーにも保存しません。送信には HTTPS が必要です。</p>
      <p>押すと選択画像の猫領域が OpenAI に送信され、最大 {MAX} 回の API 呼び出しで料金が発生します。結果はこの画面を開いている間だけ保持します。</p>
      {results.length > 0 && <p>Decisions: {summary(chosen, s => { const d = decisionFor(s); return d?.error || !d?.choice ? "error" : d.choice as Prediction; })}（エラーは正答率の分母から除外）</p>}
      {results.length > 0 && <p>同じ選択枠の明暗・模様判定: {summary(chosen, combined)}</p>}
      {error && <p role="alert" class="eval-error">{error}</p>}
    </section>
    <div class="eval-pagination"><button disabled={offset === 0 || busy} onClick={() => setOffset(Math.max(0, offset - 20))}>前へ</button><span>イベント {offset + 1}–{Math.min(offset + 20, total)} / {total}</span><button disabled={offset + 20 >= total || busy} onClick={() => setOffset(offset + 20)}>次へ</button></div>
    {loading && <p>画像を読み込み中…</p>}
    {!loading && !samples.length && <p>このページに猫の検出はありません。</p>}
    <div class="eval-grid">{samples.map(s => {
      const id = s.detection.id, truth = s.detection.pet_id_override, d = decisionFor(s);
      return <article class="eval-card" key={id}>
        <img src={s.image} alt={`検出 ${id} の猫`} />
        <small>{s.event.observed_at} / 検出 {id}</small>
        <div>正解: <button disabled={busy} class={truth === "mike" ? "active" : ""} onClick={() => assign(s, "mike")}>三毛</button> <button disabled={busy} class={truth === "chatora" ? "active" : ""} onClick={() => assign(s, "chatora")}>茶トラ</button> <button disabled={busy} class={truth === "both" ? "active" : ""} onClick={() => assign(s, "both")}>2匹とも</button> <button disabled={busy} class={truth === "false_positive" ? "active" : ""} onClick={() => assign(s, "false_positive")}>誤判定</button></div>
        <label><input type="checkbox" checked={selected.includes(id)} disabled={busy || !(truth === "mike" || truth === "chatora" || truth === "both" || truth === "false_positive") || (!selected.includes(id) && chosen.length >= MAX)} onChange={e => { setSelected(e.currentTarget.checked ? [...selected, id] : selected.filter(n => n !== id)); setResults([]); }} /> Decisions に送る</label>
        <div>明るい画素: {(features.get(id)!.brightRatio * 100).toFixed(1)}% / 明暗のばらつき: {features.get(id)!.luminanceStd.toFixed(1)} / 最大の明るい領域: {(features.get(id)!.largestBrightRatio * 100).toFixed(1)}%</div>
        <div>明るさ: {label(prediction(s))} / 明暗・模様: {label(combined(s))}</div><div>現行: {sharedPanel(s) ? "判定不能（同じパネルに複数の猫枠）" : label(s.detection.pet_class)}</div>
        {d && <div>Decisions: {d.error ? `エラー: ${d.error}` : `${label(d.choice)}${d.confidence != null ? `（confidence ${d.confidence.toFixed(2)}）` : ""}`}</div>}
      </article>;
    })}</div>
  </main>;
}
