int b_value = 40;
static int b_bss[32];
static int b_ctor_ran;
__attribute__((constructor)) static void b_ctor(void) {
    b_ctor_ran = 1;
}
int b_get(int i) {
    b_bss[i & 31] += i;
    return b_value + b_ctor_ran + b_bss[i & 31];
}
