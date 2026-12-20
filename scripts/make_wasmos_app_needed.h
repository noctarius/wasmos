/* make_wasmos_app_needed.h - the NEEDED list of a fixed-layout main module.
 *
 * A main module linked without -pie cannot name its libraries itself: wasm-ld
 * refuses a library as an input to a non-PIE link, so it writes no NEEDED
 * subsection. Such a module names them in its linker manifest instead,
 *
 *     [libraries]
 *     needed = ["libfoo.wlp", "libbar.wlp"]
 *
 * and the SDK driver writes that list into the module's dylink.0 section right
 * after linking, so the module carries its NEEDED list like any other link-set
 * member and the loader has one source for it
 * (docs/architecture/41-dynamic-libraries.md, "Consumers in Other Languages";
 * WebAssembly tool-conventions DynamicLinking.md, "The dylink.0 Section"). */
#ifndef MAKE_WASMOS_APP_NEEDED_H
#define MAKE_WASMOS_APP_NEEDED_H

/* Rewrites the wasm module at `in_path` into `out_path` (the same path is
 * allowed) with the NEEDED subsection of its dylink.0 section set to the
 * manifest's [libraries] needed list, in that order: the dylink.0 section is
 * written first, as DynamicLinking.md requires, with its other subsections
 * kept; a module without one gets one whose MEM_INFO is all zero. Each name is
 * a library package file name: non-empty, ending in ".wlp", without '/'. A
 * manifest without the list leaves the module unchanged. Fails, after a message
 * naming the file and the problem, on an unreadable or malformed module or
 * manifest. Returns 0 or -1. */
int wap_set_needed(const char* manifest_path, const char* in_path, const char* out_path);

#endif
