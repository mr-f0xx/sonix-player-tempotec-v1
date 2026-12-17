# The real end-to-end playback harness (tests/ampplay_host.c): the native
# session, real Apple store, the player's own producer, decoder, native
# FairPlay and streambridge. Needs a card root with a signed-in session
# (<root>/.local/amp-account) and an anisette state under the same root.
# Local only -- this is a manual tool, not a CI gate.
#
#   make -f hostplay.mk hostplay
#   .build/hostplay/amp_host_play

CC ?= cc
ROOT := ..
include Makefile
BUILD := .build/hostplay

# The native Apple account/FairPlay closure behind ampstream/ampkeep.
AMPNATIVE_HOST_SRC = $(ROOT)/src/system/streaming/ampapi.c \
                     $(ROOT)/src/system/streaming/ampkey.c \
                     $(ROOT)/src/system/streaming/ampnative.c \
                     $(ROOT)/src/system/streaming/ampstore.c \
                     $(ROOT)/src/system/streaming/ampstore_tables.c \
                     $(ROOT)/src/system/streaming/anisette.c \
                     $(ROOT)/src/system/account/gsa.c \
                     $(ROOT)/src/system/account/srp.c \
                     $(ROOT)/src/system/account/bignum.c \
                     $(ROOT)/src/system/account/pbkdf2.c \
                     $(ROOT)/src/system/account/plistxml.c \
                     $(ROOT)/src/system/core/base64.c

.PHONY: amp_login
amp_login: $(BUILD)/amp_login

$(BUILD)/amp_login: amp_login_host.c support.c $(CORE) $(AMPNATIVE_HOST_SRC) $(FAIRPLAY_SRC)
	@mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wno-format-truncation -o $@ amp_login_host.c support.c \
		$(CORE) $(AMPNATIVE_HOST_SRC) $(FAIRPLAY_SRC) $(LDFLAGS) $(LDLIBS)

.PHONY: hostplay
hostplay: $(BUILD)/amp_host_play

$(BUILD)/amp_host_play: ampplay_host.c support.c $(CORE) $(CODEC) $(AMPDECODE_SRC) \
						$(AMPNATIVE_HOST_SRC) $(ROOT)/src/system/decode/decode.h
	@mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -DTEST_REAL_CODECS=1 -Wno-format-truncation \
		$(shell $(PKG_CONFIG) --cflags opusfile wavpack) -o $@ ampplay_host.c support.c \
		$(CORE) $(CODEC) $(AMPDECODE_SRC) $(AMPNATIVE_HOST_SRC) $(LDFLAGS) $(LDLIBS) \
		$(shell $(PKG_CONFIG) --static --libs opusfile wavpack) \
		../src/system/streaming/podcastdl.c keep_stub.c

.PHONY: ampkeep_host
ampkeep_host: $(BUILD)/ampkeep_host

$(BUILD)/ampkeep_host: test_ampkeep_host.c support.c $(CORE) $(CODEC) $(AMPDECODE_SRC) \
					   $(AMPNATIVE_HOST_SRC) $(ROOT)/src/system/streaming/ampkeep.c \
					   $(ROOT)/src/system/streaming/ampkeep.h
	@mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -DTEST_REAL_CODECS=1 -Wno-format-truncation \
		$(shell $(PKG_CONFIG) --cflags opusfile wavpack) -o $@ test_ampkeep_host.c support.c \
		$(ROOT)/src/system/streaming/ampkeep.c \
		$(CORE) $(CODEC) $(AMPDECODE_SRC) $(AMPNATIVE_HOST_SRC) $(LDFLAGS) $(LDLIBS) \
		$(shell $(PKG_CONFIG) --static --libs opusfile wavpack) \
		../src/system/streaming/podcastdl.c keep_stub.c

# E-AC-3/Atmos playback variant: decode.c compiled with the vendored fixed-point
# E-AC-3 decoder linked (the normal test suites use SONIX_NO_EC3). Use this for
# real-account Atmos streams:
#   make -f hostplay.mk hostplay-ec3
#   AMP_HOST_ATMOS=1 AMP_HOST_QUALITY=2 AMP_HOST_ADAM=1505683988 \
#       .build/hostplay/amp_host_play_ec3
EC3_DIR := $(ROOT)/src/system/decode/ec3
EC3_HOSTPLAY_SRCS := $(EC3_DIR)/ec3dec.c $(addprefix $(EC3_DIR)/ffmpeg/,\
	ac3.c ac3_parser.c ac3dec.c ac3dec_data.c ac3dsp.c ac3tab.c \
	bswapdsp.c compat_impl.c crc.c eac3_data.c fixed_dsp.c float_dsp.c \
	fmtconvert.c kbdwin.c lfg.c mathtables.c md5.c parser_stub.c reverse.c tx.c \
	tx_float.c tx_int32.c tx_stub.c vlc.c)
EC3_HOSTPLAY_OBJS := $(patsubst $(ROOT)/src/%.c,$(BUILD)/ec3/%.o,$(EC3_HOSTPLAY_SRCS))
EC3_HOSTPLAY_CFLAGS := -DHAVE_AV_CONFIG_H -DUSE_FIXED=1 \
	-I$(EC3_DIR)/ffmpeg -I$(EC3_DIR)/ffmpeg/libavutil

$(BUILD)/ec3/%.o: $(ROOT)/src/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wno-error -Wno-unused-function -Wno-sign-compare \
		$(EC3_HOSTPLAY_CFLAGS) -c $< -o $@

.PHONY: hostplay-ec3
hostplay-ec3: $(BUILD)/amp_host_play_ec3

$(BUILD)/amp_host_play_ec3: ampplay_host.c support.c $(CORE) $(CODEC) $(AMPDECODE_SRC) \
						$(AMPNATIVE_HOST_SRC) $(EC3_HOSTPLAY_OBJS) $(ROOT)/src/system/decode/decode.h
	@mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) -USONIX_NO_EC3 $(CFLAGS) -DTEST_REAL_CODECS=1 -Wno-format-truncation \
		$(shell $(PKG_CONFIG) --cflags opusfile wavpack) -o $@ ampplay_host.c support.c \
		$(CORE) $(CODEC) $(AMPDECODE_SRC) $(AMPNATIVE_HOST_SRC) $(EC3_HOSTPLAY_OBJS) \
		$(LDFLAGS) $(LDLIBS) \
		$(shell $(PKG_CONFIG) --static --libs opusfile wavpack) \
		../src/system/streaming/podcastdl.c keep_stub.c

.PHONY: ampkeep-host-ec3
ampkeep-host-ec3: $(BUILD)/ampkeep_host_ec3

$(BUILD)/ampkeep_host_ec3: test_ampkeep_host.c support.c $(CORE) $(CODEC) $(AMPDECODE_SRC) \
					   $(AMPNATIVE_HOST_SRC) $(EC3_HOSTPLAY_OBJS) \
					   $(ROOT)/src/system/streaming/ampkeep.c \
					   $(ROOT)/src/system/streaming/ampkeep.h
	@mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) -USONIX_NO_EC3 $(CFLAGS) -DTEST_REAL_CODECS=1 -Wno-format-truncation \
		$(shell $(PKG_CONFIG) --cflags opusfile wavpack) -o $@ test_ampkeep_host.c support.c \
		$(ROOT)/src/system/streaming/ampkeep.c \
		$(CORE) $(CODEC) $(AMPDECODE_SRC) $(AMPNATIVE_HOST_SRC) $(EC3_HOSTPLAY_OBJS) \
		$(LDFLAGS) $(LDLIBS) \
		$(shell $(PKG_CONFIG) --static --libs opusfile wavpack) \
		../src/system/streaming/podcastdl.c keep_stub.c
