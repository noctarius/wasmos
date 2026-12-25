/* tls_host.c - host names of libtls.wlp's TLS client (tls_host.h). */
#include "tls_host.h"

int tls_host_ipv4(const char* host, uint8_t ip[4]) {
    for (int part = 0; part < 4; ++part) {
        uint32_t value = 0;
        int digits = 0;
        while (*host >= '0' && *host <= '9' && digits < 4) {
            if (digits == 1 && value == 0u) {
                return 0; /* a leading zero: octal to some parsers */
            }
            value = value * 10u + (uint32_t)(*host++ - '0');
            ++digits;
        }
        if (digits == 0 || digits > 3 || value > 255u) {
            return 0;
        }
        ip[part] = (uint8_t)value;
        if (part < 3 && *host++ != '.') {
            return 0;
        }
    }
    return *host == '\0';
}
