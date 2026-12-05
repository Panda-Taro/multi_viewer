# =============================================================================
# receiver/Makefile ― MultiViewer 受信部（ステップ1a）
#
#   make test            SDP の単体試験（MTL 不要）
#   make sdp-check       mv-sdp-check（SDP の解釈と受理判定の道具。MTL 不要）
#   make receiver        mv-receiver（MTL が必要。pkg-config mtl を使う）
#   make                 上の 3 つ
#
# 変数:
#   BUILD        出力先（既定 build。検証では /opt/multiviewer-verify/receiver-loopback 等）
#   PKG_CONFIG   pkg-config（PKG_CONFIG_PATH で MTL の導入先を指す）
#   RPATH_FLAGS  MTL の共有ライブラリの場所を埋め込むリンカ指定（検証スクリプトが渡す）
# =============================================================================
CC ?= gcc
BUILD ?= build
PKG_CONFIG ?= pkg-config
RPATH_FLAGS ?=
CFLAGS ?= -O2 -g
WARN := -Wall -Wextra
STD := -std=gnu11

SDP_SRC := src/mv_sdp.c
SDP_HDR := src/mv_sdp.h
RX_SRC := src/main.c src/mv_rx.c src/mv_sdp.c src/mv_netvsc_guard.c
RX_HDR := src/mv_rx.h src/mv_sdp.h src/mv_netvsc_guard.h

.PHONY: all test sdp-check receiver clean

all: test sdp-check receiver

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/test_sdp: tests/test_sdp.c $(SDP_SRC) $(SDP_HDR) | $(BUILD)
	$(CC) $(STD) $(CFLAGS) $(WARN) -o $@ tests/test_sdp.c $(SDP_SRC)

$(BUILD)/mv-sdp-check: tools/mv-sdp-check.c $(SDP_SRC) $(SDP_HDR) | $(BUILD)
	$(CC) $(STD) $(CFLAGS) $(WARN) -o $@ tools/mv-sdp-check.c $(SDP_SRC)

$(BUILD)/mv-receiver: $(RX_SRC) $(RX_HDR) | $(BUILD)
	$(CC) $(STD) $(CFLAGS) $(WARN) $$($(PKG_CONFIG) --cflags mtl) -o $@ $(RX_SRC) \
		$$($(PKG_CONFIG) --libs mtl) $(RPATH_FLAGS) -lpthread -lm

test: $(BUILD)/test_sdp
	$(BUILD)/test_sdp tests/samples

sdp-check: $(BUILD)/mv-sdp-check

receiver: $(BUILD)/mv-receiver

clean:
	rm -f $(BUILD)/test_sdp $(BUILD)/mv-sdp-check $(BUILD)/mv-receiver
