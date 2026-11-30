/* assert.h - assert(); deliberately without an include guard, so NDEBUG is
 * re-evaluated at every inclusion as ISO C requires. */
#undef assert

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
