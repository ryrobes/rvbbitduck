#include "diag.h"

#include <stdio.h>
#include <string.h>

typedef struct {
	char site[16];
	uint64_t engine;
	int set;
} DiagSite;

static DiagSite g_sites[8];
static int64_t g_batches[24];
static int g_nbatches;
static int g_mock_posts;
static int g_cache_hits;
static int g_claims;
static char g_flights[160];

void rvbbit_diag_reset(void) {
	memset(g_sites, 0, sizeof(g_sites));
	g_nbatches = 0;
	g_mock_posts = 0;
	g_cache_hits = 0;
	g_claims = 0;
	g_flights[0] = 0;
}

void rvbbit_diag_site(const char *site, uint64_t engine) {
	int i;
	if (!site) {
		return;
	}
	for (i = 0; i < 8; i++) {
		if (g_sites[i].set && strcmp(g_sites[i].site, site) == 0) {
			g_sites[i].engine = engine;
			return;
		}
	}
	for (i = 0; i < 8; i++) {
		if (!g_sites[i].set) {
			snprintf(g_sites[i].site, sizeof(g_sites[i].site), "%s", site);
			g_sites[i].engine = engine;
			g_sites[i].set = 1;
			return;
		}
	}
}

void rvbbit_diag_post(int64_t bodies, int mock) {
	if (g_nbatches < 24) {
		g_batches[g_nbatches++] = bodies;
	}
	if (mock) {
		g_mock_posts++;
	}
}

void rvbbit_diag_cache_hit(void) {
	g_cache_hits++;
}

void rvbbit_diag_flight(int flights, int members) {
	size_t used = strlen(g_flights);
	g_claims++;
	if (used + 24 < sizeof(g_flights)) {
		snprintf(g_flights + used, sizeof(g_flights) - used, "%df/%dm ", flights, members);
	}
}

void rvbbit_diag_format(char *out, int cap) {
	char batches[128];
	char sites[256];
	int i;
	int n = 0;
	if (!out || cap < 8) {
		return;
	}
	batches[0] = 0;
	for (i = 0; i < g_nbatches; i++) {
		n += snprintf(batches + n, sizeof(batches) - (size_t)n, "%s%lld", i ? "," : "", (long long)g_batches[i]);
		if (n < 0 || (size_t)n >= sizeof(batches)) {
			break;
		}
	}
	sites[0] = 0;
	n = 0;
	for (i = 0; i < 8; i++) {
		if (!g_sites[i].set) {
			continue;
		}
		n += snprintf(sites + n, sizeof(sites) - (size_t)n, "%s%s=%llx", n ? " " : "", g_sites[i].site,
		              (unsigned long long)g_sites[i].engine);
		if (n < 0 || (size_t)n >= sizeof(sites)) {
			break;
		}
	}
	snprintf(out, (size_t)cap, "posts=[%s] mock_posts=%d cache_hits=%d claims=%d flights=[%s] %s", batches, g_mock_posts,
	         g_cache_hits, g_claims, g_flights, sites);
}
