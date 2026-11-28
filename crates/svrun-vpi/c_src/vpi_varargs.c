/*
 * Variadic C shims for IEEE 1800-2023 `vpi_printf` and `vpi_mcd_printf`.
 */

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

extern int32_t svrun_vpi_log_bytes(uint32_t mcd, const char *data, size_t len);

static int32_t svrun_vpi_vprintf_common(uint32_t mcd, const char *fmt, va_list ap) {
    if (!fmt) {
        return 0;
    }
    char stack_buf[1024];
    va_list ap_copy;
    va_copy(ap_copy, ap);
    int needed = vsnprintf(stack_buf, sizeof(stack_buf), fmt, ap);
    if (needed < 0) {
        va_end(ap_copy);
        return needed;
    }
    if ((size_t)needed < sizeof(stack_buf)) {
        va_end(ap_copy);
        return svrun_vpi_log_bytes(mcd, stack_buf, (size_t)needed);
    }
    char *heap_buf = (char *)malloc((size_t)needed + 1);
    if (!heap_buf) {
        va_end(ap_copy);
        return -1;
    }
    int written = vsnprintf(heap_buf, (size_t)needed + 1, fmt, ap_copy);
    va_end(ap_copy);
    int32_t rc = (written >= 0) ? svrun_vpi_log_bytes(mcd, heap_buf, (size_t)written) : written;
    free(heap_buf);
    return rc;
}

int32_t vpi_printf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int32_t rc = svrun_vpi_vprintf_common(1u, fmt, ap);
    va_end(ap);
    return rc;
}

int32_t vpi_mcd_printf(uint32_t mcd, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int32_t rc = svrun_vpi_vprintf_common(mcd, fmt, ap);
    va_end(ap);
    return rc;
}
