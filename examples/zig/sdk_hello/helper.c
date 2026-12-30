/* helper.c - the Zig SDK smoke app's own C source (hello.zig).
 *
 * wasmos-zig compiles an app's extra .c files in its -cflags block, with the
 * -D defines given to the driver, one argument each (docs/toolchain.md,
 * "Zig"). scripts/sdk/BUILD.py passes -DSDK_HELLO_GREETING="from the C
 * helper"; a driver that drops it fails this file at compile time, and one
 * that splits it at its spaces hands the C compiler a broken define. */
#ifndef SDK_HELLO_GREETING
#error "SDK_HELLO_GREETING did not reach the C compile"
#endif

const char* sdk_hello_greeting(void);

const char* sdk_hello_greeting(void) {
    return SDK_HELLO_GREETING;
}
