extern int a_counter;
extern int a_apply(int (*)(int), int);
extern int a_call_main(int);
extern unsigned char __heap_base, __heap_end;
int main_value = 3;
int main_callback(int x) {
    return x * 2;
}
void sink(int* p) {
    p[0]++;
}
static int twice(int x) {
    return x + x;
}
unsigned long main_heap(void) {
    return (unsigned long)&__heap_base + (unsigned long)&__heap_end;
}
int wasmos_main(void) {
    return a_apply(twice, a_counter) + a_call_main(1);
}
