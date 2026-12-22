!!ARBfp1.0
OPTION NV_fragment_program2;
# gs.fcg by hand (see vu0.vp). An instruction may read ONE interpolator, and not a MUL: cgcomp sets
# the bit there that leaves the value divided by w.
#profile fp40
#program main
#var float4 in_stq : $vin.TEXCOORD0 : TEX0 : 0 : 1
#var float4 in_col : $vin.TEXCOORD1 : TEX1 : 1 : 1
#var float4 in_func : $vin.TEXCOORD2 : TEX2 : 2 : 1
#var float4 out_col : $vout.COLOR : COL : 3 : 1
#var sampler2D tex : TEXUNIT0 : texunit 0 : 4 : 1
TEMP R0;
TEMP R1;
TEMP R2;
TXP R0, fragment.texcoord[0].xyzz, texture[0], 2D;
MOV R1, fragment.texcoord[1];
MAD R2.x, R1.w, fragment.texcoord[2].x, fragment.texcoord[2].y;
MOV R2.yz, fragment.texcoord[2].xzwx;
MUL R2.yz, R2, R1.w;
MAD R2.w, R0.w, R2.x, R2.y;
MAD R0.xyz, R0, R1, R2.z;
MAD R0.w, R2.w, fragment.texcoord[0].w, -fragment.texcoord[0].w;
MAD R2.xyz, R0, R0.w, R0;
MOV result.color, R2;
END
