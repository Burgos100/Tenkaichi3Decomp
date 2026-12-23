!!ARBfp1.0
OPTION NV_fragment_program2;
# gs.fp where the texture has no alpha of its own and nothing is added: in_func is 0, 0, 1, 0 and in_stq.w is 0
# (gs_rsx3d.c apply). The same operations on the same numbers, so the same result to the last bit.
#profile fp40
#program main
#var float4 in_stq : $vin.TEXCOORD0 : TEX0 : 0 : 1
#var float4 in_col : $vin.TEXCOORD1 : TEX1 : 1 : 1
#var float4 out_col : $vout.COLOR : COL : 2 : 1
#var sampler2D tex : TEXUNIT0 : texunit 0 : 3 : 1
TEMP R0;
TEMP R1;
TXP R0, fragment.texcoord[0].xyzz, texture[0], 2D;
MOV R1, fragment.texcoord[1];
MUL R1.xyz, R0, R1;
MOV result.color, R1;
END
