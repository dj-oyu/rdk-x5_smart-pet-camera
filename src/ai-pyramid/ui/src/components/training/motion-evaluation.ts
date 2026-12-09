import type { AnnotationInput, MotionBox } from "../../lib/training-api";

export const CAT_CLASSES = ["mike", "chatora", "cat"] as const;
type Rect = { x1: number; y1: number; x2: number; y2: number };
function intersection(a: Rect, b: Rect): Rect | null {
  const r = {x1: Math.max(a.x1,b.x1), y1: Math.max(a.y1,b.y1), x2: Math.min(a.x2,b.x2), y2: Math.min(a.y2,b.y2)};
  return r.x2 > r.x1 && r.y2 > r.y1 ? r : null;
}
function unionArea(rects: Rect[]): number {
  const xs = [...new Set(rects.flatMap(r => [r.x1, r.x2]))].sort((a,b) => a-b);
  let area = 0;
  for (let i = 0; i + 1 < xs.length; i++) {
    const x1 = xs[i], x2 = xs[i+1];
    const intervals = rects.filter(r => r.x1 < x2 && r.x2 > x1).map(r => [r.y1,r.y2]).sort((a,b) => a[0]-b[0]);
    let length = 0, start = 0, end = 0, active = false;
    for (const [a,b] of intervals) {
      if (!active) { start = a; end = b; active = true; }
      else if (a > end) { length += end-start; start = a; end = b; } else end = Math.max(end,b);
    }
    if (active) length += end-start;
    area += (x2-x1)*length;
  }
  return area;
}
export type CatResult = { classLabel: string; coverage: number; matched: boolean };
export type FrameResult = { cats: CatResult[]; motionCount: number; unmatchedMotion: number };
export function evaluateFrame(annotations: AnnotationInput[], motion: MotionBox[], width: number, height: number, threshold: number): FrameResult {
  if (width <= 0 || height <= 0 || threshold <= 0 || threshold > 1) throw new Error("invalid frame or threshold");
  const cats = annotations.filter(a => CAT_CLASSES.includes(a.class_label as typeof CAT_CLASSES[number])).map(a => ({
    classLabel: a.class_label,
    rect: { x1:(a.x_center-a.width/2)*width, y1:(a.y_center-a.height/2)*height, x2:(a.x_center+a.width/2)*width, y2:(a.y_center+a.height/2)*height },
  }));
  const motionRects = motion.map(b => ({x1:b.x,y1:b.y,x2:b.x+b.w,y2:b.y+b.h}));
  const results = cats.map(c => {
    const area = (c.rect.x2-c.rect.x1)*(c.rect.y2-c.rect.y1);
    const parts = motionRects.map(r => intersection(c.rect,r)).filter((r): r is Rect => r !== null);
    const coverage = area > 0 ? Math.min(1, unionArea(parts)/area) : 0;
    return {classLabel:c.classLabel, coverage, matched:coverage >= threshold};
  });
  return { cats:results, motionCount: motionRects.length, unmatchedMotion:motionRects.filter(r => !cats.some(c => intersection(c.rect,r))).length };
}
