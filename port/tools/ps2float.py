"""The PS2's float arithmetic on the PPU's float unit: puts it into a file's optimised LLVM IR (ps3.py, BT3_FLOAT).

The unit rounds toward zero (Port_GameEnter), and then its product, its conversions to int and its sum of two numbers
of the same sign are the PS2's as they are. The rest is replaced here, after the optimiser, so that it sees the same
code as in the software build:
  - a subtraction: the PS2 keeps one bit of the smaller operand below the last place of the larger one, and drops the
    rest. In doubles, adding and taking away 2^28 times the larger operand cuts the smaller one there ("exact" only);
  - a division rounds to nearest; x / 0 goes to the software routine, which gives the largest number;
  - unsigned <-> float from 2^31 on, as the PS2's compiler does them.
Test: port/tests/ps3float."""
import re

FUNCTIONS = {
"fadd": """
define internal float @ps2.fadd(float %a, float %b) alwaysinline nounwind {
  %x = fpext float %a to double
  %y = fpext float %b to double
  %sum = fadd double %x, %y
  %product = fmul double %x, %y
  %ax = call double @llvm.fabs.f64(double %x)
  %ay = call double @llvm.fabs.f64(double %y)
  %order = fsub double %ax, %ay
  %large = call double @llvm.ppc.fsel(double %order, double %x, double %y)
  %small = call double @llvm.ppc.fsel(double %order, double %y, double %x)
  %far = fmul double %large, -268435456.0
  %there = fadd double %far, %small
  %cut = fsub double %there, %far
  %difference = fadd double %large, %cut
  %d = call double @llvm.ppc.fsel(double %product, double %sum, double %difference)
  %r = fptrunc double %d to float
  ret float %r
}
""",
"fsub": """
define internal float @ps2.fsub(float %a, float %b) alwaysinline nounwind {
  %n = fneg float %b
  %r = call float @ps2.fadd(float %a, float %n)
  ret float %r
}
""",
"fdiv": """
define internal float @ps2.fdiv(float %a, float %b) alwaysinline nounwind {
  %q = call float asm "mtfsb0 31\\0Afdivs $0,$1,$2\\0Amtfsb1 31", "=f,f,f"(float %a, float %b)
  %size = call float @llvm.fabs.f32(float %q)
  %usual = fcmp ole float %size, 0x47EFFFFFE0000000
  br i1 %usual, label %done, label %long
long:
  %ia = bitcast float %a to i32
  %ib = bitcast float %b to i32
  %il = call zeroext i32 @__divsf3(i32 zeroext %ia, i32 zeroext %ib) cold nounwind
  %l = bitcast i32 %il to float
  ret float %l
done:
  ret float %q
}
""",
"fptoui": """
define internal i32 @ps2.fptoui(float %a) alwaysinline nounwind {
  %high = fcmp oge float %a, 2147483648.0
  %less = fsub float %a, 2147483648.0
  %in = select i1 %high, float %less, float %a
  %i = fptosi float %in to i32
  %top = select i1 %high, i32 -2147483648, i32 0
  %r = or i32 %i, %top
  ret i32 %r
}
""",
"uitofp": """
define internal float @ps2.uitofp(i32 %v) alwaysinline nounwind {
  %f = sitofp i32 %v to float
  %more = fadd float %f, 4294967296.0
  %high = icmp slt i32 %v, 0
  %r = select i1 %high, float %more, float %f
  ret float %r
}
"""}
DECLARED = """
declare double @llvm.fabs.f64(double)
declare float @llvm.fabs.f32(float)
declare double @llvm.ppc.fsel(double, double, double)
declare i32 @__divsf3(i32 zeroext, i32 zeroext)
"""


def convert(text, exact):
    """The module with the PS2's arithmetic in place of the plain instructions."""
    arithmetic = "fadd|fsub|fdiv" if exact else "fdiv"
    text = re.sub(rf"= ({arithmetic}) float ([^,\n]+), ([^,\n]+)$", r"= call float @ps2.\1(float \2, float \3)", text, flags=re.M)
    text = re.sub(r"= fptoui float ([^,\n]+) to i32$", r"= call i32 @ps2.fptoui(float \1)", text, flags=re.M)
    text = re.sub(r"= uitofp i32 ([^,\n]+) to float$", r"= call float @ps2.uitofp(i32 \1)", text, flags=re.M)
    left = re.search(rf"= (?:{arithmetic}) [^\n]*float[^\n]*|= (?:fadd|fsub|fmul|fdiv|fptoui|uitofp|fptosi|sitofp) [^\n]*<\d+ x [^\n]*|"
                     r"[^\n]*@llvm\.fmuladd[^\n]*", text)
    if left:
        raise ValueError("arithmetic that is not the PS2's: " + left[0])
    for line in DECLARED.splitlines():
        name = line.partition("@")[2].partition("(")[0]
        if name and not re.search(rf"^(declare|define) [^\n]*@{re.escape(name)}\(", text, re.M):
            text += line + "\n"
    return text + "".join(FUNCTIONS.values())
