extern int b_value;
extern int b_get(int);
extern int main_callback(int);
extern void sink(int*);
typedef int (*cb_t)(int);
int a_counter = 7;
int* a_ptr = &a_counter;
int a_apply(cb_t f, int x) {
    return f(x) + b_get(x);
}
int a_call_main(int x) {
    return main_callback(x) + b_value;
}
cb_t a_get_fn(void) {
    return main_callback;
}
int a_stack(int n) {
    int v[16];
    for (int i = 0; i < 16; i++)
        v[i] = n + i;
    sink(v);
    return v[3];
}
int a_mem_size(void) {
    return __builtin_wasm_memory_size(0);
}
__attribute__((weak)) extern int a_optional(int);
int a_has_optional(void) {
    return a_optional != 0;
}
