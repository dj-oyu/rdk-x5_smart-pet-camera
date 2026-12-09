import { expect, test } from "bun:test";
import { evaluateFrame } from "./motion-evaluation";
const cat = { class_label:"mike", x_center:0.5, y_center:0.5, width:0.4, height:0.4 };
test("unions overlapping motion regions without counting overlaps twice", () => {
 const r = evaluateFrame([cat], [{x:30,y:30,w:20,h:40},{x:40,y:30,w:20,h:40},{x:0,y:0,w:2,h:2}],100,100,0.5);
 expect(r.cats[0].coverage).toBeCloseTo(0.75); expect(r.cats[0].matched).toBe(true);
 expect(r.unmatchedMotion).toBe(1);
});
test("supports two cats, ignores non-cat labels and treats empty motion as a miss", () => {
 const r = evaluateFrame([cat,{...cat,class_label:"chatora",x_center:0.1},{...cat,class_label:"other"}],[],100,100,0.1);
 expect(r.cats).toHaveLength(2); expect(r.cats.every(c=>!c.matched && c.coverage===0)).toBe(true);
});
test("one motion box may cover both cats without one-to-one matching", () => {
 const r = evaluateFrame([cat,{...cat,class_label:"chatora",x_center:0.1}], [{x:0,y:30,w:80,h:40}],100,100,0.1);
 expect(r.cats.every(c=>c.matched)).toBe(true);
});
