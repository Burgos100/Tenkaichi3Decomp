!!ARBfp1.0
OPTION NV_fragment_program2;
# The picture with its edges smoothed (smooth_edges=1): FXAA as Timothy Lottes wrote it for the consoles. The four
# corners round a pixel say which way an edge runs; the colour is the mean of four places along it, or of the inner two if
# the outer ones reached something else. gs_rsx3d.c picture_smooth gives the numbers, as edge.fp may have none of its own:
# in_col.xyz: what red, green and blue weigh, and its x is also the inner places' share of the outer ones' distance;
# in_col.w: 1/2; in_func.xy: a texel; z: 1/16; w: how far the outer places may go, in texels.
# Four registers: with more of them the RSX has fewer pixels at work at once.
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
MOV R3.xy, fragment.texcoord[2];
ADD R1.xy, fragment.texcoord[0], -R3;
ADD R1.zw, fragment.texcoord[0].xyxy, R3.xyxy;
TEX R0, R1.xyxy, texture[0], 2D;
DP3 R2.x, R0, fragment.texcoord[1];
TEX R0, R1.zyzy, texture[0], 2D;
DP3 R2.y, R0, fragment.texcoord[1];
TEX R0, R1.xwxw, texture[0], 2D;
DP3 R2.z, R0, fragment.texcoord[1];
TEX R0, R1.zwzw, texture[0], 2D;
DP3 R2.w, R0, fragment.texcoord[1];
ADD R3.xy, R2, -R2.wzwz;
ADD R1.x, -R3.x, -R3.y;
ADD R1.y, R3.x, -R3.y;
DP4 R3.z, R2, fragment.texcoord[2].zzzz;
MOV R3.w, fragment.texcoord[1].x;
MAD R3.z, R3.w, fragment.texcoord[2].z, R3.z;
MAX R1.zw, R1.xyxy, -R1.xyxy;
MIN R1.z, R1.z, R1.w;
ADD R1.z, R1.z, R1.z;
ADD R1.z, R1.z, R3.z;
RCP R1.z, R1.z;
MUL R1.xy, R1, R1.z;
MIN R1.xy, R1, fragment.texcoord[2].w;
MAX R1.xy, R1, -fragment.texcoord[2].w;
MOV R0.xy, fragment.texcoord[2];
MUL R1.xy, R1, R0;
MIN R3.xy, R2, R2.zwzw;
MIN R3.x, R3.x, R3.y;
MAX R2.xy, R2, R2.zwzw;
MAX R3.y, R2.x, R2.y;
TEX R0, fragment.texcoord[0], texture[0], 2D;
DP3 R2.x, R0, fragment.texcoord[1];
MIN R3.x, R3.x, R2.x;
MAX R3.y, R3.y, R2.x;
MUL R1.zw, R1.xyxy, R3.w;
ADD R2.xy, fragment.texcoord[0], R1.zwzw;
ADD R2.zw, fragment.texcoord[0].xyxy, -R1.zwzw;
TEX R0, R2.xyxy, texture[0], 2D;
TEX R2, R2.zwzw, texture[0], 2D;
ADD R0, R0, R2;
ADD R2.xy, fragment.texcoord[0], R1;
ADD R2.zw, fragment.texcoord[0].xyxy, -R1.xyxy;
TEX R1, R2.xyxy, texture[0], 2D;
TEX R2, R2.zwzw, texture[0], 2D;
ADD R1, R1, R2;
ADD R1, R1, R0;
MOV R3.w, fragment.texcoord[1].w;
MUL R1, R1, R3.w;
DP3 R3.z, R1, fragment.texcoord[1];
MUL R3.z, R3.z, R3.w;
SLT R2.x, R3.z, R3.x;
SLT R2.y, R3.y, R3.z;
ADD R2.x, R2.x, R2.y;
ADD R0, R0, -R1;
MAD R0, R0, R2.x, R1;
MUL R0, R0, R3.w;
MOV R0.w, fragment.texcoord[0].z;
MOV result.color, R0;
END
