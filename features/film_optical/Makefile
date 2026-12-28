# Runtime archives contain only the engine. Reference data is linked into
# the host producer; the test fixture is generated from that producer.
HOST_CC ?= gcc
HOST_AR ?= ar
CROSS ?= arm-none-eabi-
PYTHON ?= python3
QEMU_ARM ?= $(or $(shell command -v qemu-arm || command -v qemu-arm-static),qemu-arm)
OUT ?= build
TEST := ../../tests/film_optical

SRC := film_pack.c film_classic.c film_spectral.c film_cache.c film_lut.c \
       film_diffusion.c film_lab_diffusion.c film_grain.c film_develop.c film_develop_ui.c
HEADERS := film_optical.h film_internal.h film_develop_ui.h film_pack_format.h
FLAGS := -std=c99 -pedantic -Wall -Wextra -Werror -O2 -ffp-contract=off -I.
ARM := -mcpu=cortex-a7 -mthumb -mfpu=neon-vfpv4 -mfloat-abi=softfp -mno-unaligned-access \
       -ffreestanding -fno-builtin -fno-common -fno-stack-protector -fno-pic -fno-pie
LINK := -nostdlib -Wl,-e,_start,-z,noexecstack
HOST := $(OUT)/libfilm_optical_host.a
LIB := $(OUT)/libfilm_optical.a
ARM_OBJ := $(SRC:%.c=$(OUT)/arm/%.o)
# Only privileged cache maintenance changes in QEMU user mode.
USER_OBJ := $(filter-out $(OUT)/arm/film_lut.o,$(ARM_OBJ)) $(OUT)/user/film_lut.o
CLI_SRC := cli/film_prebake.c cli/film_reference.c
FIXTURE := $(OUT)/fixture_pack.c $(TEST)/fixture.c
LAB := $(addprefix $(TEST)/,test_lab.c test_pack.c test_pixels.c test_color.c test_cache.c)
SEAMS := $(TEST)/test_seams.c
PSF := $(TEST)/test_psf.c
ENTRY := $(TEST)/qemu_entry.S
TEST_HDR := $(TEST)/fixture.h cli/film_reference.h $(HEADERS)

.PHONY: all cli precache rom-check host-parity host-test qemu-test cli-test verify
.DELETE_ON_ERROR:
all: $(LIB) $(HOST) cli
cli: $(OUT)/film-prebake

precache: cli
	mkdir -p $(OUT)/sd-card
	$(OUT)/film-prebake $(OUT)/sd-card --all
	$(OUT)/film-prebake $(OUT)/sd-card --all --check

$(OUT) $(OUT)/host $(OUT)/arm $(OUT)/user:
	mkdir -p $@

$(OUT)/host/%.o: %.c $(HEADERS) Makefile | $(OUT)/host
	$(HOST_CC) $(FLAGS) -fstack-usage -c $< -o $@

$(OUT)/arm/%.o: %.c $(HEADERS) Makefile | $(OUT)/arm
	$(CROSS)gcc $(FLAGS) $(ARM) -fstack-usage -c $< -o $@

$(OUT)/user/film_lut.o: film_lut.c $(HEADERS) Makefile | $(OUT)/user
	$(CROSS)gcc $(FLAGS) $(ARM) -DFO_USER_MODE -fstack-usage -c $< -o $@

$(LIB): $(ARM_OBJ)
	$(CROSS)ar rcs $@ $^

$(HOST): $(SRC:%.c=$(OUT)/host/%.o)
	$(HOST_AR) rcs $@ $^

$(OUT)/film-prebake: $(CLI_SRC) cli/film_reference.h cli/film_rom.inc $(HOST)
	$(HOST_CC) $(FLAGS) $(CLI_SRC) $(HOST) -o $@

$(OUT)/fixture_pack.c: $(OUT)/film-prebake $(TEST)/embed_pack.py
	$(PYTHON) -B $(TEST)/embed_pack.py $< $@

$(OUT)/host_lab: $(LAB) $(FIXTURE) $(TEST_HDR) $(HOST)
	$(HOST_CC) $(FLAGS) $(LAB) $(FIXTURE) $(HOST) -o $@

$(OUT)/host_seams: $(SEAMS) $(FIXTURE) $(TEST_HDR) $(HOST)
	$(HOST_CC) $(FLAGS) -pthread $(SEAMS) $(FIXTURE) $(HOST) -o $@

$(OUT)/psf_test: $(PSF) $(FIXTURE) $(TEST_HDR) $(HOST)
	$(HOST_CC) $(FLAGS) $(PSF) $(FIXTURE) $(HOST) -lm -o $@

$(OUT)/test_sd: $(TEST)/test_sd.c $(HOST)
	$(HOST_CC) $(FLAGS) $^ -o $@

$(OUT)/qemu_lab.elf: $(ENTRY) $(LAB) $(FIXTURE) $(TEST_HDR) $(USER_OBJ)
	$(CROSS)gcc $(FLAGS) $(ARM) $(LINK) -DFO_QEMU $(ENTRY) $(LAB) $(FIXTURE) $(USER_OBJ) -o $@

$(OUT)/qemu_seams.elf: $(ENTRY) $(SEAMS) $(FIXTURE) $(TEST_HDR) $(USER_OBJ)
	$(CROSS)gcc $(FLAGS) $(ARM) $(LINK) -DFO_QEMU $(ENTRY) $(SEAMS) $(FIXTURE) $(USER_OBJ) -o $@

rom-check:
	$(PYTHON) -B cli/make_rom.py --check

cli-test: $(OUT)/film-prebake $(OUT)/test_sd
	$(PYTHON) -B $(TEST)/test_cli.py $^

host-parity: $(OUT)/host_lab $(OUT)/host_seams
	$(OUT)/host_lab > $(OUT)/host.log || { cat $(OUT)/host.log; exit 1; }
	cat $(OUT)/host.log
	$(OUT)/host_seams > $(OUT)/host_seams.log || { cat $(OUT)/host_seams.log; exit 1; }
	cat $(OUT)/host_seams.log

host-test: host-parity $(OUT)/psf_test rom-check cli-test
	$(OUT)/psf_test

qemu-test: host-parity $(OUT)/qemu_lab.elf $(OUT)/qemu_seams.elf
	$(QEMU_ARM) -cpu cortex-a7 $(OUT)/qemu_lab.elf > $(OUT)/qemu.log || { cat $(OUT)/qemu.log; exit 1; }
	$(QEMU_ARM) -cpu cortex-a7 $(OUT)/qemu_seams.elf > $(OUT)/qemu_seams.log || { cat $(OUT)/qemu_seams.log; exit 1; }
	cmp $(OUT)/host.log $(OUT)/qemu.log
	cmp $(OUT)/host_seams.log $(OUT)/qemu_seams.log
	@echo "PASS Cortex-A7 NEON == host scalar (core and strip seams)"

verify: all host-test qemu-test
