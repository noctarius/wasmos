/* helper.c - the Rust SDK smoke app's own C source (hello.rs).
 *
 * wasmos-rustc compiles an app's extra .c files with the SDK's clang and the
 * -D defines given to the driver (docs/toolchain.md, "Rust").
 * scripts/sdk/BUILD.py passes -DSDK_HELLO_ANSWER=42 -DSDK_HELLO_C_HELPER; a
 * driver that drops them fails this file at compile time. */
#ifndef SDK_HELLO_C_HELPER
#error "SDK_HELLO_C_HELPER did not reach the C compile"
#endif
#ifndef SDK_HELLO_ANSWER
#error "SDK_HELLO_ANSWER did not reach the C compile"
#endif

int sdk_hello_answer(void);

int sdk_hello_answer(void) {
    return SDK_HELLO_ANSWER;
}
