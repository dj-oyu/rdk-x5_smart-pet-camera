import { useSignal, useSignalEffect } from "@preact/signals";
import { useRef } from "preact/hooks";
import {
  fetchFrame,
  fetchMotion,
  frameImageUrl,
  saveAnnotations,
  type TrainingFrame,
  type AnnotationInput,
  type MotionBox,
} from "../../lib/training-api";
import {
  annotationToBBox,
  bboxToInput,
  classColor,
  DEFAULT_CLASSES,
  type BBox,
  withBoxClass,
  withoutBox,
} from "./annotation-model";
import { evaluateFrame } from "./motion-evaluation";
import { AnnotationSidebar } from "./annotation-sidebar";
import { AnnotationToolbar } from "./annotation-toolbar";

export function AnnotateCanvas({
  frame,
  onDone,
  onStatusChange,
  onNext,
  onPrev,
  frameIndex,
  frameTotal,
  navigating = false,
}: {
  frame: TrainingFrame;
  onDone: () => void;
  onStatusChange: (frame: TrainingFrame, status: "approved" | "rejected") => void;
  onNext?: () => void;
  onPrev?: () => void;
  frameIndex?: number;
  frameTotal?: number;
  navigating?: boolean;
}) {
  const canvasRef = useRef<HTMLCanvasElement>(null);
  const imgRef = useRef<HTMLImageElement | null>(null);
  const bboxes = useSignal<BBox[]>([]);
  const selectedIdx = useSignal<number | null>(null);
  const currentClass = useSignal(DEFAULT_CLASSES[0]);
  const drawing = useSignal(false);
  const drawStart = useSignal<{ x: number; y: number } | null>(null);
  const drawEnd = useSignal<{ x: number; y: number } | null>(null);
  const saving = useSignal(false);
  const dirty = useSignal(false);
  const imgLoaded = useSignal(false);
  const canvasSize = useSignal({ w: 0, h: 0 });
  const annotationsLoaded = useSignal(false);
  const annotationError = useSignal("");
  const motionBoxes = useSignal<MotionBox[] | null>(null);
  const motionError = useSignal("");
  const showMotion = useSignal(true);
  const forceDraw = useSignal(false);
  const threshold = useSignal(10);

  // Load existing annotations — frame.id is a prop (not a signal), runs once
  useSignalEffect(() => {
    let active = true;
    fetchFrame(frame.id).then((data) => {
      if (!active) return;
      bboxes.value = data.annotations.map(annotationToBBox);
      annotationsLoaded.value = true;
    }).catch(() => { if (active) annotationError.value = "アノテーションを読み込めません。再表示してください。"; });
    return () => { active = false; };
  });

  useSignalEffect(() => {
    let active = true;
    fetchMotion(frame.id).then(boxes => { if (active) motionBoxes.value = boxes; })
      .catch(() => { if (active) motionError.value = "動き枠の情報を取得できません。0件とは扱いません。"; });
    return () => { active = false; };
  });

  // Load image — frame.id is a prop, runs once
  useSignalEffect(() => {
    const img = new Image();
    img.onload = () => {
      imgRef.current = img;
      imgLoaded.value = true;
    };
    img.onerror = () => { annotationError.value = "画像を読み込めません。再表示してください。"; };
    img.src = frameImageUrl(frame.id);
    return () => { img.onload = null; img.onerror = null; };
  });

  const getCanvasScale = () => {
    const canvas = canvasRef.current;
    if (!canvas || !imgRef.current) return { sx: 1, sy: 1, ox: 0, oy: 0 };
    const img = imgRef.current;
    const cw = canvas.width;
    const ch = canvas.height;
    const scale = Math.min(cw / img.width, ch / img.height);
    const ox = (cw - img.width * scale) / 2;
    const oy = (ch - img.height * scale) / 2;
    return { sx: scale, sy: scale, ox, oy };
  };

  const canvasToNorm = (cx: number, cy: number) => {
    const { sx, ox, oy } = getCanvasScale();
    const img = imgRef.current!;
    const px = (cx - ox) / sx;
    const py = (cy - oy) / sx;
    return { nx: px / img.width, ny: py / img.height };
  };

  const normToCanvas = (nx: number, ny: number) => {
    const { sx, ox, oy } = getCanvasScale();
    const img = imgRef.current!;
    return { cx: nx * img.width * sx + ox, cy: ny * img.height * sx + oy };
  };

  const redraw = () => {
    const canvas = canvasRef.current;
    const img = imgRef.current;
    if (!canvas || !img) return;
    const ctx = canvas.getContext("2d")!;
    const { sx, ox, oy } = getCanvasScale();

    ctx.clearRect(0, 0, canvas.width, canvas.height);
    ctx.fillStyle = "#1a1a2e";
    ctx.fillRect(0, 0, canvas.width, canvas.height);
    ctx.drawImage(img, ox, oy, img.width * sx, img.height * sx);

    if (showMotion.value && motionBoxes.value) {
      ctx.strokeStyle = "#00cfff";
      ctx.lineWidth = 2;
      ctx.setLineDash([6, 4]);
      for (const box of motionBoxes.value) {
        ctx.strokeRect(ox + box.x * sx, oy + box.y * sx, box.w * sx, box.h * sx);
      }
      ctx.setLineDash([]);
    }

    // Draw existing bboxes
    bboxes.value.forEach((box, i) => {
      const tl = normToCanvas(box.x_center - box.width / 2, box.y_center - box.height / 2);
      const br = normToCanvas(box.x_center + box.width / 2, box.y_center + box.height / 2);
      const w = br.cx - tl.cx;
      const h = br.cy - tl.cy;

      const isSelected = selectedIdx.value === i;
      ctx.strokeStyle = isSelected ? "#ff0" : classColor(box.class_label);
      ctx.lineWidth = isSelected ? 3 : 2;
      ctx.strokeRect(tl.cx, tl.cy, w, h);

      // Label
      const label = `${box.class_label}`;
      ctx.font = "bold 13px monospace";
      const tm = ctx.measureText(label);
      ctx.fillStyle = ctx.strokeStyle;
      ctx.fillRect(tl.cx, tl.cy - 18, tm.width + 8, 18);
      ctx.fillStyle = "#000";
      ctx.fillText(label, tl.cx + 4, tl.cy - 4);
    });

    // Draw in-progress bbox
    if (drawing.value && drawStart.value && drawEnd.value) {
      const x = Math.min(drawStart.value.x, drawEnd.value.x);
      const y = Math.min(drawStart.value.y, drawEnd.value.y);
      const w = Math.abs(drawEnd.value.x - drawStart.value.x);
      const h = Math.abs(drawEnd.value.y - drawStart.value.y);
      ctx.strokeStyle = "#0ff";
      ctx.lineWidth = 2;
      ctx.setLineDash([6, 4]);
      ctx.strokeRect(x, y, w, h);
      ctx.setLineDash([]);
    }
  };

  const handleMouseDown = (e: PointerEvent) => {
    if (!annotationsLoaded.value || !imgLoaded.value || saving.value) return;
    const canvas = canvasRef.current!;
    const rect = canvas.getBoundingClientRect();
    const x = (e.clientX - rect.left) * (canvas.width / rect.width);
    const y = (e.clientY - rect.top) * (canvas.height / rect.height);

    // Check if clicking on existing bbox
    const { nx, ny } = canvasToNorm(x, y);
    const hitIdx = bboxes.value.findIndex((b) => {
      const left = b.x_center - b.width / 2;
      const right = b.x_center + b.width / 2;
      const top = b.y_center - b.height / 2;
      const bottom = b.y_center + b.height / 2;
      return nx >= left && nx <= right && ny >= top && ny <= bottom;
    });

    if (hitIdx >= 0 && !e.shiftKey && !forceDraw.value) {
      selectedIdx.value = hitIdx;
      return;
    }

    // Start drawing new bbox
    forceDraw.value = false;
    selectedIdx.value = null;
    drawing.value = true;
    canvas.setPointerCapture(e.pointerId);
    drawStart.value = { x, y };
    drawEnd.value = { x, y };
  };

  const handleMouseMove = (e: PointerEvent) => {
    if (!drawing.value) return;
    const canvas = canvasRef.current!;
    const rect = canvas.getBoundingClientRect();
    const x = (e.clientX - rect.left) * (canvas.width / rect.width);
    const y = (e.clientY - rect.top) * (canvas.height / rect.height);
    drawEnd.value = { x, y };
  };

  const handleMouseUp = () => {
    if (!drawing.value || !drawStart.value || !drawEnd.value) return;
    drawing.value = false;

    const s = drawStart.value;
    const e = drawEnd.value;
    const minSize = 5;
    if (Math.abs(e.x - s.x) < minSize || Math.abs(e.y - s.y) < minSize) {
      drawStart.value = null;
      drawEnd.value = null;
      return;
    }

    // Convert to normalized coords
    const tl = canvasToNorm(Math.min(s.x, e.x), Math.min(s.y, e.y));
    const br = canvasToNorm(Math.max(s.x, e.x), Math.max(s.y, e.y));

    const width = Math.max(0, Math.min(1, br.nx) - Math.max(0, tl.nx));
    const height = Math.max(0, Math.min(1, br.ny) - Math.max(0, tl.ny));
    const x_center = Math.max(0, tl.nx) + width / 2;
    const y_center = Math.max(0, tl.ny) + height / 2;

    if (width > 0.005 && height > 0.005) {
      bboxes.value = [
        ...bboxes.value,
        { class_label: currentClass.value, x_center, y_center, width, height },
      ];
      selectedIdx.value = bboxes.value.length - 1;
      dirty.value = true;
    }

    drawStart.value = null;
    drawEnd.value = null;
  };

  const handleDelete = () => {
    if (saving.value) return;
    if (selectedIdx.value === null) return;
    bboxes.value = withoutBox(bboxes.value, selectedIdx.value);
    selectedIdx.value = null;
    dirty.value = true;
  };

  const handleClassChange = (cls: string) => {
    if (saving.value) return;
    if (selectedIdx.value !== null) {
      bboxes.value = withBoxClass(bboxes.value, selectedIdx.value, cls);
      dirty.value = true;
    }
    currentClass.value = cls;
  };

  const handleSave = async () => {
    if (!annotationsLoaded.value || !imgLoaded.value || saving.value || drawing.value || !dirty.value) return;
    saving.value = true;
    const submitted = bboxes.value;
    try {
      const inputs: AnnotationInput[] = submitted.map(bboxToInput);
      await saveAnnotations(frame.id, inputs);
      dirty.value = bboxes.peek() !== submitted;
    } catch (e) {
      alert(`Save failed: ${e}`);
    } finally {
      saving.value = false;
    }
  };

  const handleKeyDown = (e: KeyboardEvent) => {
    const target = e.target as HTMLElement | null;
    if (target && (/^(INPUT|TEXTAREA|SELECT)$/.test(target.tagName) || target.isContentEditable) && e.key !== "Escape") return;
    if (saving.value) return;
    if (e.key === "Delete" || e.key === "Backspace") {
      handleDelete();
    } else if (e.key === "Escape") {
      if (drawing.value) {
        drawing.value = false;
        drawStart.value = null;
        drawEnd.value = null;
      } else {
        if (!dirty.value || confirm("未保存の変更を破棄しますか？")) onDone();
      }
    } else if (e.key === "s" && (e.ctrlKey || e.metaKey)) {
      e.preventDefault();
      handleSave();
    } else if (e.key === "ArrowRight" && !e.ctrlKey && !e.metaKey && !drawing.value) {
      e.preventDefault();
      if (!dirty.value || confirm("未保存の変更を破棄しますか？")) onNext?.();
    } else if (e.key === "ArrowLeft" && !e.ctrlKey && !e.metaKey && !drawing.value) {
      e.preventDefault();
      if (!dirty.value || confirm("未保存の変更を破棄しますか？")) onPrev?.();
    }
  };

  // Keydown listener — no signal reads in setup, runs once
  useSignalEffect(() => {
    document.addEventListener("keydown", handleKeyDown);
    return () => document.removeEventListener("keydown", handleKeyDown);
  });

  // Resize canvas to fill container.
  // Multiply by devicePixelRatio so the buffer matches physical pixels;
  // CSS flex:1 keeps the display size at CSS pixels → sharp on HiDPI.
  // Writes canvasSize only — no signal reads here, runs once.
  useSignalEffect(() => {
    const resize = () => {
      const canvas = canvasRef.current;
      if (!canvas) return;
      const parent = canvas.parentElement;
      if (!parent) return;
      const dpr = window.devicePixelRatio || 1;
      canvas.width = parent.clientWidth * dpr;
      canvas.height = parent.clientHeight * dpr;
      canvasSize.value = { w: canvas.width, h: canvas.height };
    };
    resize();
    window.addEventListener("resize", resize);
    return () => window.removeEventListener("resize", resize);
  });

  // Redraw — reads canvasSize (resize), imgLoaded, and all signals touched
  // inside redraw() (bboxes, drawEnd, selectedIdx, drawing, drawStart).
  useSignalEffect(() => {
    canvasSize.value; // subscribe to resize
    if (imgLoaded.value) redraw();
  });

  return (
    <div class="annotate-view">
      <AnnotationToolbar
        frame={frame}
        currentClass={currentClass.value}
        selected={selectedIdx.value !== null}
        boxCount={bboxes.value.length}
        dirty={dirty.value}
        saving={saving.value || !annotationsLoaded.value || !imgLoaded.value}
        navigating={navigating}
        frameIndex={frameIndex}
        frameTotal={frameTotal}
        onDone={() => { if (!saving.value && (!dirty.value || confirm("未保存の変更を破棄しますか？"))) onDone(); }}
        onPrev={onPrev && (() => { if (!saving.value && (!dirty.value || confirm("未保存の変更を破棄しますか？"))) onPrev(); })}
        onNext={onNext && (() => { if (!saving.value && (!dirty.value || confirm("未保存の変更を破棄しますか？"))) onNext(); })}
        onClassChange={handleClassChange}
        onDelete={handleDelete}
        onSave={handleSave}
        onStatusChange={(selected, status) => {
          if (!annotationsLoaded.value || !imgLoaded.value || saving.value) return;
          if (dirty.value) { alert("先に枠を保存してください。"); return; }
          onStatusChange(selected, status);
        }}
      />
      <div class="motion-frame-info">
        <button type="button" disabled={saving.value} class={forceDraw.value ? "active" : ""} onClick={() => { forceDraw.value = !forceDraw.value; if (forceDraw.value) selectedIdx.value = null; }}>別の猫の枠を描く{forceDraw.value ? "（オン）" : ""}</button>{" "}
        <label><input type="checkbox" checked={showMotion.value} onChange={e => { showMotion.value = e.currentTarget.checked; }} /> 動き枠を表示（水色の点線）</label>{" "}
        <label>一致とみなす猫枠の被覆率 <input type="number" min="1" max="100" value={threshold.value} onInput={e => { threshold.value = Math.max(1, Math.min(100, Number(e.currentTarget.value) || 1)); }} /> %</label>
        {motionError.value ? <span role="alert"> {motionError.value}</span> : motionBoxes.value === null ? <span> 動き情報を取得中…</span> : (() => {
          const r = evaluateFrame(bboxes.value, motionBoxes.value, frame.width, frame.height, threshold.value / 100);
          return <span> 動き枠 {r.motionCount} / 猫枠 {r.cats.length} / 一致 {r.cats.filter(c => c.matched).length} / 猫枠と重ならない動き枠 {r.unmatchedMotion} {dirty.value && "（未保存の枠を含む）"}<br />{r.cats.map((c, i) => <span key={i}>{c.classLabel} {i+1}: 被覆率 {(c.coverage*100).toFixed(1)}%（{c.matched ? "一致" : "未検出"}）　</span>)}</span>;
        })()}
        {annotationError.value && <div role="alert">{annotationError.value}</div>}
        <div>動き枠は猫の一部を捉える領域です。枠の重なりは猫の有無や種類を判定しません。保存タイミングにより、動き枠が同一フレームと完全同期していない場合があります。</div>
      </div>
      <div class="annotate-canvas-wrap">
        <canvas
          ref={canvasRef}
          onPointerDown={handleMouseDown}
          onPointerMove={handleMouseMove}
          onPointerUp={handleMouseUp}
          onPointerCancel={() => { drawing.value = false; drawStart.value = null; drawEnd.value = null; }}
        />
      </div>
      <AnnotationSidebar
        boxes={bboxes.value}
        selectedIndex={selectedIdx.value}
        onSelect={(index) => (selectedIdx.value = index)}
        onDelete={(index) => {
          if (saving.value || !annotationsLoaded.value) return;
          bboxes.value = withoutBox(bboxes.value, index);
          if (selectedIdx.value === index) selectedIdx.value = null;
          dirty.value = true;
        }}
      />
    </div>
  );
}
