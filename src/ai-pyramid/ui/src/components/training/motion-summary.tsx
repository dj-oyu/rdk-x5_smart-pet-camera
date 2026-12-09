import { useEffect, useRef, useState } from "preact/hooks";
import { fetchFrame, fetchFrames, fetchMotion, type TrainingFrame, type TrainingAnnotation, type MotionBox } from "../../lib/training-api";
import { evaluateFrame } from "./motion-evaluation";

type RecordRow = { frame: TrainingFrame; annotations: TrainingAnnotation[]; motion: MotionBox[] };
export function MotionSummary() {
  const [rows, setRows] = useState<RecordRow[]>([]);
  const [threshold, setThreshold] = useState(10);
  const [busy, setBusy] = useState(false);
  const [progress, setProgress] = useState(0);
  const [total, setTotal] = useState(0);
  const [unavailable, setUnavailable] = useState(0);
  const [error, setError] = useState("");
  const [completed, setCompleted] = useState(false);
  const generation = useRef(0);
  useEffect(() => () => { generation.current++; }, []);
  async function run() {
    const current = ++generation.current;
    setRows([]); setProgress(0); setTotal(0); setUnavailable(0); setError(""); setBusy(true); setCompleted(false);
    let done = 0, missed = 0;
    const collected: RecordRow[] = [];
    try {
      let offset = 0;
      while (true) {
        const page = await fetchFrames("approved", 100, offset);
        if (generation.current !== current) return;
        setTotal(page.total);
        for (let i = 0; i < page.frames.length; i += 3) {
          const batch = await Promise.all(page.frames.slice(i, i + 3).map(async frame => {
            try {
              const [details, motion] = await Promise.all([fetchFrame(frame.id), fetchMotion(frame.id)]);
              if (details.frame.status !== "approved") return null;
              return {frame, annotations:details.annotations, motion};
            } catch { return null; }
          }));
          if (generation.current !== current) return;
          for (const row of batch) { if (row) collected.push(row); else missed++; }
          done += batch.length; setProgress(done); setUnavailable(missed); setRows([...collected]);
        }
        offset += page.frames.length;
        if (!page.frames.length || offset >= page.total) break;
      }
      if (generation.current === current) setCompleted(true);
    } catch (e) { if (generation.current === current) setError(String(e)); }
    finally { if (generation.current === current) setBusy(false); }
  }
  const evaluated = rows.map(r => evaluateFrame(r.annotations, r.motion, r.frame.width, r.frame.height, threshold / 100));
  const cats = evaluated.flatMap(r => r.cats);
  const motion = evaluated.reduce((n,r) => n+r.motionCount, 0);
  const unmatched = evaluated.reduce((n,r) => n+r.unmatchedMotion, 0);
  const blank = evaluated.filter(r => r.cats.length === 0);
  const pct = (n:number,d:number) => d ? `${(100*n/d).toFixed(1)}%` : "—";
  return <section class="motion-summary">
    <h2>夜間フレームと動き検出の比較</h2>
    <p>確認済みの画像だけを集計します。猫なし画像も枠を描かずに「確認済み」にしてください。途中で猫が隠れていても画像に見える猫を1匹ずつ囲みます。</p>
    <label>一致とする被覆率 <input type="number" min="1" max="100" value={threshold} onInput={e => setThreshold(Math.max(1, Math.min(100, Number(e.currentTarget.value) || 1)))} /> %</label>{" "}
    <button type="button" disabled={busy} onClick={run}>確認済みの画像を集計</button>{" "}
    {busy && <button type="button" onClick={() => { generation.current++; setBusy(false); }}>中止</button>}
    {(busy || completed || error) && <p>処理 {progress} / {total} 枚・動き情報などを取得できず除外 {unavailable} 枚 {busy ? "（処理中）" : completed ? "（完了）" : "（未完了）"}</p>}
    {error && <p role="alert">集計を完了できません: {error}</p>}
    {(rows.length > 0 || completed) && <>
      <p>猫の正解枠: {cats.filter(c => c.matched).length} / {cats.length} 一致（{pct(cats.filter(c => c.matched).length,cats.length)}）</p>
      {(["mike", "chatora", "cat"] as const).map(cls => { const group = cats.filter(c => c.classLabel === cls); return <p key={cls}>{cls === "mike" ? "三毛" : cls === "chatora" ? "茶トラ" : "種類不明の猫"}: {group.filter(c => c.matched).length} / {group.length} 一致（{pct(group.filter(c => c.matched).length,group.length)}）</p>; })}
      <p>動き枠: 猫枠と重なる {motion-unmatched} / {motion}、重ならない {unmatched}。猫なし画像 {blank.length} 枚のうち動き枠あり {blank.filter(r=>r.motionCount>0).length} 枚。</p>
    </>}
    <p>被覆率は人の猫枠内で動き枠が覆う面積の割合です。重なった動き枠は重複して数えません。1つの動き枠が複数の猫を覆う場合もあります。「猫枠と重ならない動き」は人や他の動きも含むため、猫検出の誤検出率ではありません。</p>
    <p>動き枠は保存時の直前までに蓄積された情報で、画像と完全に同時とは限りません。収集画像は餌場の動きに偏り、連続画像も含むため、この結果は全夜間映像の検出率ではありません。メタデータ欠落・取得エラーは0枠として扱いません。</p>
  </section>;
}
