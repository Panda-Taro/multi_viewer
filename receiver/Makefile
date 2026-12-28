# =============================================================================
# receiver/Makefile ― MultiViewer 受信部（ステップ1a〜1d）
#
#   make test            SDP、受け付けの判定（mv_admit）、共有メモリ（mv_ipc）の単体試験（MTL 不要）
#   make sdp-check       mv-sdp-check（SDP の解釈と受理判定の道具。MTL 不要）
#   make consumer        mv-ipc-consumer（共有メモリを読む検証用の受け側。MTL 不要）
#   make receiver        mv-receiver（MTL が必要。pkg-config mtl を使う）
#   make feeder          shm-feeder（合成部への試験入力。検証専用、MTL 不要。ステップ1d）
#   make                 上の 5 つ
#
# 変数:
#   BUILD        出力先（既定 build。検証では /opt/multiviewer-verify/receiver-1b 等）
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
IPC_SRC := src/mv_ipc.c
IPC_HDR := src/mv_ipc.h
ADMIT_SRC := src/mv_admit.c
ADMIT_HDR := src/mv_admit.h
RX_SRC := src/main.c src/mv_rx.c src/mv_sdp.c src/mv_ipc.c src/mv_admit.c src/mv_netvsc_guard.c src/mv_sch_info.c
RX_HDR := src/mv_rx.h src/mv_sdp.h src/mv_ipc.h src/mv_admit.h src/mv_netvsc_guard.h src/mv_sch_info.h

.PHONY: all test sdp-check consumer receiver feeder clean

all: test sdp-check consumer receiver feeder

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/test_sdp: tests/test_sdp.c $(SDP_SRC) $(SDP_HDR) | $(BUILD)
	$(CC) $(STD) $(CFLAGS) $(WARN) -o $@ tests/test_sdp.c $(SDP_SRC)

$(BUILD)/test_admit: tests/test_admit.c $(ADMIT_SRC) $(ADMIT_HDR) $(SDP_SRC) $(SDP_HDR) $(IPC_HDR) | $(BUILD)
	$(CC) $(STD) $(CFLAGS) $(WARN) -o $@ tests/test_admit.c $(ADMIT_SRC) $(SDP_SRC)

$(BUILD)/test_ipc: tests/test_ipc.c $(IPC_SRC) $(IPC_HDR) | $(BUILD)
	$(CC) $(STD) $(CFLAGS) $(WARN) -o $@ tests/test_ipc.c $(IPC_SRC) -lpthread -lrt

$(BUILD)/mv-sdp-check: tools/mv-sdp-check.c $(SDP_SRC) $(SDP_HDR) | $(BUILD)
	$(CC) $(STD) $(CFLAGS) $(WARN) -o $@ tools/mv-sdp-check.c $(SDP_SRC)

$(BUILD)/mv-ipc-consumer: tools/mv-ipc-consumer.c $(IPC_SRC) $(IPC_HDR) | $(BUILD)
	$(CC) $(STD) $(CFLAGS) $(WARN) -Isrc -o $@ tools/mv-ipc-consumer.c $(IPC_SRC) -lrt -lm

# 検証専用（製品・systemd のユニットには含めない）。受信部と同じ mv_ipc.h／mv_ipc.c で書く
$(BUILD)/shm-feeder: tests/shm-feeder.c $(IPC_SRC) $(IPC_HDR) | $(BUILD)
	$(CC) $(STD) $(CFLAGS) $(WARN) -Isrc -o $@ tests/shm-feeder.c $(IPC_SRC) -lrt -lm

$(BUILD)/mv-receiver: $(RX_SRC) $(RX_HDR) | $(BUILD)
	$(CC) $(STD) $(CFLAGS) $(WARN) $$($(PKG_CONFIG) --cflags mtl) -o $@ $(RX_SRC) \
		$$($(PKG_CONFIG) --libs mtl) $(RPATH_FLAGS) -lpthread -lrt -lm

test: $(BUILD)/test_sdp $(BUILD)/test_admit $(BUILD)/test_ipc
	$(BUILD)/test_sdp tests/samples
	$(BUILD)/test_admit
	$(BUILD)/test_ipc

sdp-check: $(BUILD)/mv-sdp-check

consumer: $(BUILD)/mv-ipc-consumer

receiver: $(BUILD)/mv-receiver

feeder: $(BUILD)/shm-feeder

clean:
	rm -f $(BUILD)/test_sdp $(BUILD)/test_admit $(BUILD)/test_ipc $(BUILD)/mv-sdp-check $(BUILD)/mv-ipc-consumer \
		$(BUILD)/mv-receiver $(BUILD)/shm-feeder
