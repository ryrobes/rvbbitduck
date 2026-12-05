#pragma once

#include <stdint.h>

/* One process-wide trace. File scope in diag.c, not an inline C++ static. */
#ifdef __cplusplus
extern "C" {
#endif

void rvbbit_diag_reset(void);
void rvbbit_diag_site(const char *site, uint64_t engine);
void rvbbit_diag_post(int64_t bodies, int mock);
void rvbbit_diag_cache_hit(void);
void rvbbit_diag_flight(int flights, int members);
void rvbbit_diag_format(char *out, int cap);

#ifdef __cplusplus
}
#endif
