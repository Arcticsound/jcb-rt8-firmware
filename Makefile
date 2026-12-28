# JCB RT8 MIDI Recorder - portable core build/tests.
# Firmware and app live elsewhere (sibling-owned); this Makefile
# only builds core/ + tests/ on the host.

CC ?= cc
CFLAGS ?= -std=c11 -Wall -Wextra -Werror -O2
CPPFLAGS += -Icore

BUILD := build

.PHONY: test test-asan test-drums test-drums-asan demo clean

test: $(BUILD)/test_rt8
	./$(BUILD)/test_rt8

$(BUILD)/test_rt8: core/rt8.c core/rt8.h tests/test_rt8.c
	mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) core/rt8.c tests/test_rt8.c -o $@

test-asan: $(BUILD)/test_rt8_asan
	./$(BUILD)/test_rt8_asan

$(BUILD)/test_rt8_asan: core/rt8.c core/rt8.h tests/test_rt8.c
	mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -g -O1 \
		-fsanitize=address,undefined -fno-sanitize-recover=all \
		core/rt8.c tests/test_rt8.c -o $@

test-drums: $(BUILD)/test_drums
	./$(BUILD)/test_drums

$(BUILD)/test_drums: core/drums.c core/drums.h core/drum_samples.h \
		tests/test_drums.c
	mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) core/drums.c tests/test_drums.c \
		-o $@ -lm

test-drums-asan: $(BUILD)/test_drums_asan
	./$(BUILD)/test_drums_asan

$(BUILD)/test_drums_asan: core/drums.c core/drums.h \
		core/drum_samples.h tests/test_drums.c
	mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -g -O1 \
		-fsanitize=address,undefined -fno-sanitize-recover=all \
		core/drums.c tests/test_drums.c -o $@ -lm

demo:
	python3 tools/make_demo.py

clean:
	rm -rf $(BUILD)
