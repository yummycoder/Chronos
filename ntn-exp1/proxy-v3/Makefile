# [chronos-sn-v2 P3b] Chronos NR proxy on the fork's v3 nFAPI codec (libnfapi_nr_lib + libnfapi_common from ~/chronos/ntn/p3/build)
# with the Chronos-modified PNF layer (pnf/). PROXY_MU: 1 = 30 kHz (default), 0 = 15 kHz.
B := /home/ubuntu/chronos/ntn/p3/build
PROXY_MU ?= 1
OAIFLAGS := $(shell cat oai-flags.txt)
INC := -I src -I pnf/public_inc -I pnf/inc -I compat
DEF := -DPROXY_MU=$(PROXY_MU) -DMAX_GNB=8 -DMAX_UES=16
CSRC := src/nfapi_pnf.c src/nfapiutils.c src/queue.c src/sc_receiver.c pnf/src/pnf.c pnf/src/pnf_p7.c pnf/src/pnf_interface.c pnf/src/pnf_p7_interface.c src/compat_stubs.c
CXXSRC := src/proxy.cc src/nr_proxy.cc src/ntn_p4.cc
OBJ := $(patsubst %.c,obj/%.o,$(CSRC)) $(patsubst %.cc,obj/%.o,$(CXXSRC))
LIBS := $(B)/nfapi/open-nFAPI/nfapi/libnfapi_nr_lib.a $(B)/nfapi/open-nFAPI/common/libnfapi_common.a $(B)/nfapi/open-nFAPI/fapi/libnr_fapi_p7.a $(B)/nfapi/open-nFAPI/fapi/libnr_fapi_p5.a $(B)/nfapi/open-nFAPI/fapi/libnr_fapi_common.a $(B)/nfapi/open-nFAPI/nfapi/libnfapi_lte_lib.a
proxy: $(OBJ)
	g++ -mcmodel=large -o $@ $(OBJ) -Wl,--start-group $(LIBS) -Wl,--end-group -lsctp -lpthread -lm -lz
obj/%.o: %.c
	@mkdir -p $(dir $@); cd $(B) && gcc -std=gnu11 -O2 -Wall -mcmodel=large $(DEF) $(addprefix -I$(CURDIR)/,$(subst -I ,,$(INC))) $(OAIFLAGS) -c $(CURDIR)/$< -o $(CURDIR)/$@
obj/%.o: %.cc
	@mkdir -p $(dir $@); cd $(B) && g++ -std=c++17 -O2 -Wall -mcmodel=large $(DEF) $(addprefix -I$(CURDIR)/,$(subst -I ,,$(INC))) $(OAIFLAGS) -c $(CURDIR)/$< -o $(CURDIR)/$@
clean:
	rm -rf obj proxy
