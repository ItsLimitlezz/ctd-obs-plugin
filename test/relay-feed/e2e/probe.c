/*
 * hls-e2e.sh's probe: http_probe_get (src/http-client.c) and rf_classify (src/obs/relay-feed-core.c) against
 * relay_stub.py, as the CTD Relay Feed source asks after a failed attempt. Prints one line:
 *   http=<code> code=<problem code> retry_after=<s> state=<rf_state_name> detail=<problem detail>
 */

#include "http-client.h"
#include "obs/relay-feed-core.h"

#include <curl/curl.h>
#include <stdio.h>

int main(int argc, char **argv)
{
	if (argc < 3) {
		fprintf(stderr, "usage: probe URL TOKEN\n");
		return 2;
	}
	curl_global_init(CURL_GLOBAL_DEFAULT);
	struct http_probe p;
	http_probe_get(argv[1], argv[2], NULL, NULL, &p);
	printf("http=%ld code=%s retry_after=%d state=%s detail=%s\n", p.http_code, p.code, p.retry_after_s,
	       rf_state_name(rf_classify(p.http_code, p.code)), p.detail);
	curl_global_cleanup();
	return 0;
}
