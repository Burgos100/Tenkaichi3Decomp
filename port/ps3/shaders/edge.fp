!!ARBfp1.0
OPTION NV_fragment_program2;
# The outline round a fighter: in_col * in_func.x where the table's red for this pixel's object number is above that of a
# pixel next to it. PC: port/src/gs/shaders/outline.frag. in_func.y, z: from the alpha to the table's coordinate; w: a
# pixel across; in_col.w: one down, over that. No {constants} here: cgcomp -a leaves them out of the program without a word.
# Four registers: with more of them the RSX has fewer pixels at work at once.
#profile fp40
#program main
#var float4 in_stq : $vin.TEXCOORD0 : TEX0 : 0 : 1
#var float4 in_col : $vin.TEXCOORD1 : TEX1 : 1 : 1
#var float4 in_func : $vin.TEXCOORD2 : TEX2 : 2 : 1
#var float4 out_col : $vout.COLOR : COL : 3 : 1
#var sampler2D tex : TEXUNIT0 : texunit 0 : 4 : 1
#var sampler2D table : TEXUNIT1 : texunit 1 : 5 : 1
TEMP R0;
TEMP R1;
TEMP R2;
TEMP R3;
MOV R1, fragment.texcoord[0].xyxy;
MOV R2, R1;
ADD R1.x, R1.x, fragment.texcoord[2].w;
ADD R1.z, R1.z, -fragment.texcoord[2].w;
MOV R3.x, fragment.texcoord[1].w;
MAD R2.y, R3.x, fragment.texcoord[2].w, R2.y;
MAD R2.w, -R3.x, fragment.texcoord[2].w, R2.w;
TEX R0, R1.xyxy, texture[0], 2D;
MOV R3.x, R0.w;
TEX R0, R1.zwzw, texture[0], 2D;
MOV R3.y, R0.w;
TEX R0, R2.xyxy, texture[0], 2D;
MOV R3.z, R0.w;
TEX R0, R2.zwzw, texture[0], 2D;
MOV R3.w, R0.w;
MAD R3, R3, fragment.texcoord[2].y, fragment.texcoord[2].z;
TEX R0, fragment.texcoord[0], texture[0], 2D;
MAD R2.x, R0.w, fragment.texcoord[2].y, fragment.texcoord[2].z;
TEX R0, R3.xxxx, texture[1], 2D;
MOV R1.x, R0.x;
TEX R0, R3.yyyy, texture[1], 2D;
MOV R1.y, R0.x;
TEX R0, R3.zzzz, texture[1], 2D;
MOV R1.z, R0.x;
TEX R0, R3.wwww, texture[1], 2D;
MOV R1.w, R0.x;
TEX R0, R2.xxxx, texture[1], 2D;
SLT R1, R1, R0.xxxx;
DP4_SAT R1.x, R1, R1;
MOV R2.x, fragment.texcoord[2].x;
MUL R2.x, R1.x, R2.x;
MOV R0, fragment.texcoord[1];
MUL R0, R0, R2.x;
MOV result.color, R0;
END
