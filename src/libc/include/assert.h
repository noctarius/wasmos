/* assert.h - assert() and static_assert; deliberately without an include guard,
 * so NDEBUG is re-evaluated at every inclusion as ISO C requires. */
#undef assert

/* C11 7.2: static_assert expands to _Static_assert. C23 and C++ make it a
 * keyword, so it is defined only for C before C23. */
#if !defined(__cplusplus) && (!defined(__STDC_VERSION__) || __STDC_VERSION__ < 202311L) &&         \
    !defined(static_assert)
#define static_assert _Static_assert
#endif

#ifdef NDEBUG
#define assert(expr) ((void)0)
#else

#ifdef __cplusplus
extern "C" {
#endif

/* Print "assertion failed: <expr> (<file>:<line>)" to the console and abort(). */
void wasmos_assert_fail(const char* expr, const char* file, int line);

#ifdef __cplusplus
}
#endif

#define assert(expr) ((expr) ? (void)0 : wasmos_assert_fail(#expr, __FILE__, __LINE__))
#endif
