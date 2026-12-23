!!ARBfp1.0
OPTION NV_fragment_program2;
# The picture with its edges smoothed (smooth_edges=1): FXAA as Timothy Lottes wrote it for the consoles. The four
# corners round a pixel say which way an edge runs; the colour is the mean of four places along it, or of the inner two if
# the outer ones reached something else. gs_rsx3d.c picture_smooth gives the numbers, as edge.fp may have none of its own:
# in_col.xyz: what red, green and blue weigh, and its x is also the inner places' share of the outer ones' distance;
# in_col.w: 1/2; in_func.xy: a texel; z: 1/16; w: how far the outer places may go, in texels.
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
TEMP R3;
TEMP R4;
TEMP R5;
TEMP R6;
TEMP R7;
MOV R1, fragment.texcoord[0].xyxy;
MOV R2, fragment.texcoord[2];
MOV R3, fragment.texcoord[1];
ADD R4.xy, R1, -R2;
ADD R4.zw, R1, R2.xyxy;
TEX R0, R4.xyxy, texture[0], 2D;
DP3 R5.x, R0, R3;
TEX R0, R4.zyzy, texture[0], 2D;
DP3 R5.y, R0, R3;
TEX R0, R4.xwxw, texture[0], 2D;
DP3 R5.z, R0, R3;
TEX R0, R4.zwzw, texture[0], 2D;
DP3 R5.w, R0, R3;
ADD R6.xy, R5, -R5.wzwz;
ADD R7.x, -R6.x, -R6.y;
ADD R7.y, R6.x, -R6.y;
DP4 R6.z, R5, R2.zzzz;
MAD R6.z, R2.z, R3.x, R6.z;
MAX R6.xy, R7, -R7;
MIN R6.x, R6.x, R6.y;
ADD R6.x, R6.x, R6.x;
ADD R6.x, R6.x, R6.z;
RCP R6.x, R6.x;
MUL R7.xy, R7, R6.x;
MIN R7.xy, R7, R2.w;
MAX R7.xy, R7, -R2.w;
MUL R7.xy, R7, R2;
TEX R0, R1.xyxy, texture[0], 2D;
DP3 R7.z, R0, R3;
MIN R6.xy, R5, R5.zwzw;
MIN R6.x, R6.x, R6.y;
MIN R6.x, R6.x, R7.z;
MAX R6.yz, R5.xxyy, R5.zzww;
MAX R6.y, R6.y, R6.z;
MAX R6.y, R6.y, R7.z;
MUL R5.xy, R7, R3.x;
ADD R4.xy, R1, R5;
ADD R4.zw, R1, -R5.xyxy;
TEX R0, R4.xyxy, texture[0], 2D;
TEX R5, R4.zwzw, texture[0], 2D;
ADD R0, R0, R5;
ADD R4.xy, R1, R7;
ADD R4.zw, R1, -R7.xyxy;
TEX R5, R4.xyxy, texture[0], 2D;
TEX R4, R4.zwzw, texture[0], 2D;
ADD R5, R5, R4;
ADD R5, R5, R0;
MUL R5, R5, R3.w;
DP3 R6.z, R5, R3;
MUL R6.z, R6.z, R3.w;
SLT R6.x, R6.z, R6.x;
SLT R6.y, R6.y, R6.z;
ADD R6.x, R6.x, R6.y;
ADD R0, R0, -R5;
MAD R0, R0, R6.x, R5;
MUL R0, R0, R3.w;
MOV R0.w, fragment.texcoord[0].z;
MOV result.color, R0;
END
