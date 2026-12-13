/* [chronos-sn-v2 P3b] Symbols referenced by code that the NR-only proxy never runs. */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
void exit_function(const char *file, const char *function, const int line, const char *s, const int assert)
{
  fprintf(stderr, "exit_function %s:%s:%d %s\n", file, function, line, s ? s : "");
  (void)assert;
  abort();
}
void transfer_downstream_nfapi_msg_to_proxy(void *msg) { (void)msg; fprintf(stderr, "LTE proxy path not built\n"); abort(); }
void transfer_downstream_sfn_sf_to_proxy(uint16_t sfn_sf) { (void)sfn_sf; fprintf(stderr, "LTE proxy path not built\n"); abort(); }
