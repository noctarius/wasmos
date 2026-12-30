/* helper.c - the Rust SDK smoke app's own C source (hello.rs).
 *
 * wasmos-rustc compiles an app's extra .c files with the SDK's clang and the
 * -D defines given to the driver, one argument each (docs/toolchain.md,
 * "Rust"). scripts/sdk/BUILD.py passes -DSDK_HELLO_ANSWER=42,
 * -DSDK_HELLO_C_HELPER and -DSDK_HELLO_GREETING="from the C helper"; a driver
 * that drops them fails this file at compile time, and one that splits the
 * greeting at its spaces hands clang a broken define. */
#ifndef SDK_HELLO_C_HELPER
#error "SDK_HELLO_C_HELPER did not reach the C compile"
#endif
#ifndef SDK_HELLO_ANSWER
#error "SDK_HELLO_ANSWER did not reach the C compile"
#endif
#ifndef SDK_HELLO_GREETING
#error "SDK_HELLO_GREETING did not reach the C compile"
#endif

int sdk_hello_answer(void);
const char* sdk_hello_greeting(void);

int sdk_hello_answer(void) {
    return SDK_HELLO_ANSWER;
}

const char* sdk_hello_greeting(void) {
    return SDK_HELLO_GREETING;
}
