/* [chronos-sn-v2 P3b] Narrow C API between the C++ proxy (proxy.cc, nr_proxy.cc) and the PNF glue (nfapi_pnf.c).
 * v3 nfapi_pnf_interface.h pulls in PHY/defs_gNB.h, which is not C++-clean, so the C++ side includes only the nFAPI
 * message headers and these declarations. NR only (the LTE proxy is not built). */
#ifndef NR_PNF_API_H
#define NR_PNF_API_H
#include <stdint.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
#include "debug.h"
#include "nfapi_interface.h"
#include "nfapi_nr_interface.h"
#include "nfapi_nr_interface_scf.h"
uint16_t nfapi_get_sfnslot(const void *msg, size_t length);   /* from nfapiutils.c (nfapiutils.h pulls nfapi_pnf_interface.h) */
extern int num_ues;   /* defined in proxy.cc */
extern int num_gnb;
/* 2023.w50 sfn/slot packing used inside the proxy (removed from v3 nfapi_interface.h) */
#ifndef NFAPI_SFNSLOT2SFN
#define NFAPI_SFNSLOT2SFN(_sfnslot) ((_sfnslot) >> 6)
#define NFAPI_SFNSLOT2SLOT(_sfnslot) ((_sfnslot) & 0x3F)
#define NFAPI_SFNSLOT2HEX(_sfn, _slot) (((_sfn) << 6) | ((_slot) & 0x3F))
#endif
void configure_nr_nfapi_pnf(int id, const char *vnf_ip_addr, int vnf_p5_port, const char *pnf_ip_addr, int pnf_p7_port, int vnf_p7_port);
void *oai_slot_task(void *context);
void oai_slot_init();
void oai_slot_handle_msg_from_ue(int phy_id, const void *msg, size_t len, uint16_t nem_id);
void transfer_downstream_nfapi_msg_to_nr_proxy(uint16_t id, void *msg);
void transfer_downstream_sfn_slot_to_proxy(uint16_t id, uint16_t sfn_slot);
#ifdef __cplusplus
}
#endif
#endif
