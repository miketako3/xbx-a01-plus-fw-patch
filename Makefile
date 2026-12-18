CC       := clang
CFLAGS   := -O2 -Wall -Wextra -Werror
LDFLAGS  := -framework IOKit -framework CoreFoundation

FLASHER  := build/xbx_mcu_flasher
DIAG     := build/xbx_shift_diag
STOCK_FW := fw/mcu_stock.bin

.PHONY: all flasher diag fetch patch patch-xonly patch-sync1px clean

all: flasher diag

flasher: $(FLASHER)

diag: $(DIAG)

$(FLASHER): src/xbx_mcu_flasher.c
	@mkdir -p build
	$(CC) $(CFLAGS) $< $(LDFLAGS) -o $@

$(DIAG): src/xbx_shift_diag.c
	@mkdir -p build
	$(CC) $(CFLAGS) $< $(LDFLAGS) -o $@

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
