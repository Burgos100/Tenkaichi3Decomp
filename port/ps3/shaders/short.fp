!!ARBfp1.0
OPTION NV_fragment_program2;
# gs.fp without what most draws do not use: in_func.z, in_func.w and in_stq.w are 0 (gs_rsx3d.c apply).
# The same operations on the same numbers, so the same result to the last bit.
#profile fp40
#program main
#var float4 in_stq : $vin.TEXCOORD0 : TEX0 : 0 : 1
#var float4 in_col : $vin.TEXCOORD1 : TEX1 : 1 : 1
#var float4 in_func : $vin.TEXCOORD2 : TEX2 : 2 : 1
#var float4 out_col : $vout.COLOR : COL : 3 : 1
#var sampler2D tex : TEXUNIT0 : texunit 0 : 4 : 1
TEMP R0;
TEMP R1;
TXP R0, fragment.texcoord[0].xyzz, texture[0], 2D;
MOV R1, fragment.texcoord[1];
MAD R1.w, R1.w, fragment.texcoord[2].x, fragment.texcoord[2].y;
MUL result.color, R0, R1;
END
