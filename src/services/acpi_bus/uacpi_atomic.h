/* uacpi_atomic.h - uACPI's atomic helpers for acpi-bus (UACPI_OVERRIDE_ATOMIC).
 *
 * uACPI's own definitions (libs/uacpi/include/uacpi/platform/atomic.h) use
 * read-modify-write atomics, which neither wasm3 nor WARP implements: the
 * sanctioned threads-proposal support covers atomic loads, stores and fences
 * only (AGENTS.md), and a module containing i32.atomic.rmw fails to load.
 * uACPI runs on acpi-bus's one thread (acpi_enum.c), so nothing observes an
 * operation half done, and plain memory accesses give the semantics the
 * helpers promise: cmpxchg is strong and updates *expected on failure, inc
 * and dec return the new value. Not for use where a second thread runs uACPI. */
#ifndef WASMOS_UACPI_ATOMIC_H
#define WASMOS_UACPI_ATOMIC_H

#include <uacpi/platform/compiler.h>

#define UACPI_DO_CMPXCHG(ptr, expected, desired)                                                   \
    ({                                                                                             \
        __typeof__(*(ptr))* uacpi_p_ = (__typeof__(*(ptr))*)(ptr);                                 \
        __typeof__(*(ptr))* uacpi_e_ = (__typeof__(*(ptr))*)(expected);                            \
        int uacpi_ok_ = *uacpi_p_ == *uacpi_e_;                                                    \
        if (uacpi_ok_) {                                                                           \
            *uacpi_p_ = (desired);                                                                 \
        } else {                                                                                   \
            *uacpi_e_ = *uacpi_p_;                                                                 \
        }                                                                                          \
        uacpi_ok_;                                                                                 \
    })

#define uacpi_atomic_cmpxchg16(ptr, expected, desired) UACPI_DO_CMPXCHG(ptr, expected, desired)
#define uacpi_atomic_cmpxchg32(ptr, expected, desired) UACPI_DO_CMPXCHG(ptr, expected, desired)
#define uacpi_atomic_cmpxchg64(ptr, expected, desired) UACPI_DO_CMPXCHG(ptr, expected, desired)

#define uacpi_atomic_load8(ptr) (*(volatile __typeof__(*(ptr))*)(ptr))
#define uacpi_atomic_load16(ptr) (*(volatile __typeof__(*(ptr))*)(ptr))
#define uacpi_atomic_load32(ptr) (*(volatile __typeof__(*(ptr))*)(ptr))
#define uacpi_atomic_load64(ptr) (*(volatile __typeof__(*(ptr))*)(ptr))

#define uacpi_atomic_store8(ptr, value) ((void)(*(volatile __typeof__(*(ptr))*)(ptr) = (value)))
#define uacpi_atomic_store16(ptr, value) ((void)(*(volatile __typeof__(*(ptr))*)(ptr) = (value)))
#define uacpi_atomic_store32(ptr, value) ((void)(*(volatile __typeof__(*(ptr))*)(ptr) = (value)))
#define uacpi_atomic_store64(ptr, value) ((void)(*(volatile __typeof__(*(ptr))*)(ptr) = (value)))

#define uacpi_atomic_inc16(ptr) (++*(ptr))
#define uacpi_atomic_inc32(ptr) (++*(ptr))
#define uacpi_atomic_inc64(ptr) (++*(ptr))

#define uacpi_atomic_dec16(ptr) (--*(ptr))
#define uacpi_atomic_dec32(ptr) (--*(ptr))
#define uacpi_atomic_dec64(ptr) (--*(ptr))

#define uacpi_atomic_load_ptr(ptr_to_ptr) uacpi_atomic_load32(ptr_to_ptr)
#define uacpi_atomic_store_ptr(ptr_to_ptr, value) uacpi_atomic_store32(ptr_to_ptr, value)

#endif
