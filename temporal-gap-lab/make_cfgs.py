#!/usr/bin/env python3 -I
"""Generate encoder cfg files for the temporal-layer matrix."""
import os

HERE = os.path.dirname(os.path.abspath(__file__))
YUV = f"{HERE}/motion_320x240_96.yuv"
LAYER = f"{HERE}/layer_lab.cfg"

TEMPLATE = """UsageType                        0
SimulcastAVC                     0
SourceWidth                      320
SourceHeight                     240
InputFile       {yuv}
OutputFile      {out}
MaxFrameRate                     30
FramesToBeEncoded                96

TemporalLayerNum                 {tl}
IntraPeriod                      0
SpsPpsIDStrategy                 0
EnableFrameCropping              0
EntropyCodingModeFlag            0
MaxNalSize                       0
ComplexityMode                   0

LoopFilterDisableIDC             0
LoopFilterAlphaC0Offset          0
LoopFilterBetaOffset             0

MultipleThreadIdc                1
UseLoadBalancing                 0

RCMode                           -1
TargetBitrate                    5000
MaxOverallBitrate                0
EnableFrameSkip                  0
MaxQp                            51
MinQp                            0

EnableDenoise                    0
EnableSceneChangeDetection       0
EnableBackgroundDetection        0
EnableAdaptiveQuantization       0

EnableLongTermReference          {ltr}
LtrMarkPeriod                    {ltrper}
LongTermReferenceNumber          {ltrnum}

PrefixNALAddingCtrl              0
NumLayers                        1
LayerCfg         {layer}
"""

for tl, ltr, ltrper, ltrnum, tag in [
    (1, 0, 30, 0, "tl1"),
    (2, 0, 30, 0, "tl2"),
    (3, 0, 30, 0, "tl3"),
    (4, 1, 8, 2, "tl4ltr"),
]:
    cfg = TEMPLATE.format(yuv=YUV, out=f"{HERE}/{tag}.264", tl=tl, ltr=ltr,
                          ltrper=ltrper, ltrnum=ltrnum, layer=LAYER)
    p = f"{HERE}/enc_{tag}.cfg"
    open(p, "w").write(cfg)
    print("wrote", p)
