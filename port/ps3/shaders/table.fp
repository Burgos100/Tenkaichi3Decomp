!!ARBfp1.0
OPTION NV_fragment_program2;
# A byte of a surface through a table of 256 colours, one row of texels (gs_rsx3d.c table_get): the GS's PSMT8H passes.
# PC: port/src/gs/shaders/dclut.frag. in_func: which byte, as the table's coordinate = red * x + alpha * y + z.
#profile fp40
#program main
#var float4 in_stq : $vin.TEXCOORD0 : TEX0 : 0 : 1
#var float4 in_func : $vin.TEXCOORD2 : TEX2 : 1 : 1
#var float4 out_col : $vout.COLOR : COL : 2 : 1
#var sampler2D tex : TEXUNIT0 : texunit 0 : 3 : 1
#var sampler2D table : TEXUNIT1 : texunit 1 : 4 : 1
TEMP R0;
TEMP R1;
TXP R0, fragment.texcoord[0].xyzz, texture[0], 2D;
MAD R1.x, R0.x, fragment.texcoord[2].x, fragment.texcoord[2].z;
MAD R1.x, R0.w, fragment.texcoord[2].y, R1.x;
TEX R0, R1.xxxx, texture[1], 2D;
MOV result.color, R0;
END
