CC       := clang
CFLAGS   := -O2 -Wall -Wextra -Werror
LDFLAGS  := -framework IOKit -framework CoreFoundation
PORTABLE_CC ?= cc
WINDOWS_CC  ?= x86_64-w64-mingw32-gcc

FLASHER  := build/xbx_mcu_flasher
DIAG     := build/xbx_shift_diag
PORTABLE := build/xbx_mcu_flasher_portable
PORTABLE_WIN := build/xbx_mcu_flasher_portable.exe
STOCK_FW := fw/mcu_stock.bin

.PHONY: all flasher diag portable-linux portable-windows fetch patch patch-xonly patch-sync1px clean

all: flasher diag

flasher: $(FLASHER)

diag: $(DIAG)

portable-linux: $(PORTABLE)

portable-windows: $(PORTABLE_WIN)

$(FLASHER): src/xbx_mcu_flasher.c
	@mkdir -p build
	$(CC) $(CFLAGS) $< $(LDFLAGS) -o $@

$(DIAG): src/xbx_shift_diag.c
	@mkdir -p build
	$(CC) $(CFLAGS) $< $(LDFLAGS) -o $@

$(PORTABLE): src/xbx_mcu_flasher_portable.c
	@mkdir -p build
	$(PORTABLE_CC) $(CFLAGS) $< -o $@

$(PORTABLE_WIN): src/xbx_mcu_flasher_portable.c
	@mkdir -p build
	$(WINDOWS_CC) $(CFLAGS) -D__USE_MINGW_ANSI_STDIO=1 $< -o $@ -lsetupapi -lhid

fetch:
	python3 scripts/fetch_stock_fw.py --output $(STOCK_FW)

patch: $(STOCK_FW)
	python3 scripts/build_patch.py --input $(STOCK_FW) --out-dir build

patch-xonly: $(STOCK_FW)
	python3 scripts/build_patch.py --input $(STOCK_FW) --out-dir build --follow-preset deadzone --no-bfi --shift-mode x-only

patch-sync1px: $(STOCK_FW)
	python3 scripts/build_patch.py --input $(STOCK_FW) --out-dir build --follow-preset deadzone --no-bfi --shift-mode sync-1px

clean:
	rm -rf build
