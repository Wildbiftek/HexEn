"""The confidence lab is display-only. No game, weights or SDK required."""
import unittest
import numpy as np

from scripts.confidence_study import H, W, TILE, FEATURES, coefficients, features, render, train
from scripts.pace_game import verify_quality


class ConfidenceStudyTests(unittest.TestCase):
    def test_attachment_and_visibility(self):
        base=np.full((H,W,3),104,np.uint8)
        warped=base.copy()
        warped[40:80,20:60]=121
        row=dict(shift_dx=0,shift_dy=0,age_frames=2)
        x,d=features(base,base,warped,row,256,60)
        n=(H//TILE)*(W//TILE)
        self.assertEqual(x.shape,(n,len(FEATURES)))
        self.assertEqual(d.shape,(n,9,3))
        self.assertTrue(np.all(x[:,FEATURES.index("guide_error")]==0))
        one=np.ones((n,1),np.float32)
        self.assertTrue(np.array_equal(render(base,warped,one,0*one),warped))
        changed=render(base,warped,.7*one,3*one)
        self.assertTrue(np.array_equal(changed[warped==base],base[warped==base]))
        self.assertGreater(changed[50,30,0],104)
        self.assertLess(changed[50,30,0],121)

    def test_bounds_and_output_shape(self):
        keep,offset=coefficients(np.array([[100,100],[-100,-100],[0,0]],np.float32))
        self.assertEqual(keep.shape,(3,1))
        self.assertEqual(offset.shape,(3,1))
        self.assertTrue(((keep>=0)&(keep<=1)).all())
        self.assertTrue((np.abs(offset)<=3).all())

    def test_one_output_pair_per_tile(self):
        rng=np.random.default_rng(42)
        x=rng.normal(size=(32,len(FEATURES))).astype(np.float32)
        delta=rng.normal(size=(32,9,3)).astype(np.float32)
        for width,lighting,guard in ((0,True,False),(12,False,False),(12,True,True)):
            predict=train(x,delta,delta,width=width,lighting=lighting,guard=guard,steps=2)
            keep,offset=predict(x[:7])
            self.assertEqual(keep.shape,(7,1))
            self.assertEqual(offset.shape,(7,1))
            self.assertTrue(np.all(keep>=(.7 if guard else 0)))
            self.assertTrue(np.all(np.abs(offset)<=(1 if guard else 3)))
            if not lighting:
                self.assertTrue(np.all(offset==0))

    def test_quality_rejects_silent_fallback(self):
        s=dict(overall=dict(overlay_presents_ok=100),effect_rate="full",effect_prediction=False,
               neural_variant=0,config=dict(native_mode=True,hdr_active=True,preset="2x_320_384"),
               capture=dict(actual="Window WGC"),presentation="Auto",opaque_fallbacks=0,
               opaque_frames=100,hybrid=dict(frames=100,cpu_frames=0))
        verify_quality(s,False)
        for key,value in (("effect_rate","adaptive"),("opaque_frames",99),("opaque_fallbacks",1),
                          ("hybrid",dict(frames=0,cpu_frames=100))):
            with self.assertRaises(ValueError):
                verify_quality(dict(s,**{key:value}),False)
        s.update(presentation="Compatible",opaque_frames=0,hybrid=dict(frames=0,cpu_frames=0))
        verify_quality(s,True)
