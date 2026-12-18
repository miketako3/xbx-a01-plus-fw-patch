CC       := clang
CFLAGS   := -O2 -Wall -Wextra -Werror
LDFLAGS  := -framework IOKit -framework CoreFoundation

TARGET   := build/xbx_mcu_flasher
STOCK_FW := fw/mcu_stock.bin

.PHONY: all flasher fetch patch clean

all: flasher

flasher: $(TARGET)

$(TARGET): src/xbx_mcu_flasher.c
	@mkdir -p build
	$(CC) $(CFLAGS) $< $(LDFLAGS) -o $@

fetch:
	python3 scripts/fetch_stock_fw.py --output $(STOCK_FW)

patch: $(STOCK_FW)
	python3 scripts/build_patch.py --input $(STOCK_FW) --out-dir build

clean:
	rm -rf build
