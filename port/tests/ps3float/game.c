/* The float operations as the game's sources have them: the PS3 pipeline compiles this file as one of its own
   (run.sh), and test.c compares what comes out with the software routines. */
float t_add(float a, float b) { return a + b; }
float t_sub(float a, float b) { return a - b; }
float t_mul(float a, float b) { return a * b; }
float t_div(float a, float b) { return a / b; }
float t_mul_add(float a, float b, float c) { return a * b + c; }
int t_int(float a) { return (int)a; }
unsigned t_unsigned(float a) { return (unsigned)a; }
float t_from_int(int a) { return (float)a; }
float t_from_unsigned(unsigned a) { return (float)a; }
int t_order(float a, float b) { return (a < b) | (a <= b) << 1 | (a == b) << 2 | (a != b) << 3 | (a >= b) << 4 | (a > b) << 5; }
