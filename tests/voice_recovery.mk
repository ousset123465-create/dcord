# The call's watchdog and in-place recovery (tests/voice_recovery.c), the DAVE re-add with the real libdave
# (tests/voice_dave_readd.c) and 14 people through the real engine (tests/voice_stress.c). Included by the Makefile.
#   make voice-recovery      all three, with their output
.PHONY: voice-recovery
VR_OBJ := $(patsubst %.c,$(HOST_BUILD)/%.o,$(filter-out tests/selftest.c,$(SELFTEST_SRC)))
$(HOST_BUILD)/tests/voice_recovery.o $(HOST_BUILD)/tests/voice_dave_readd.o: src/voice.c src/voice_health.h | build/build_config.h
$(HOST_BUILD)/tests/voice_stress.o: src/voice_audio.c src/voice_health.h | build/build_config.h
$(HOST_BUILD)/src/voice.o $(HOST_BUILD)/src/voice_audio.o: src/voice_health.h
$(HOST_BUILD)/voice-recovery-test: $(HOST_BUILD)/tests/voice_recovery.o $(filter-out %/src/voice.o,$(VR_OBJ))
	@$(HOST_CC) -o $@ $^ $(HOST_DAVE_LINK) -lm $(HOST_LDFLAGS)
$(HOST_BUILD)/voice-dave-readd-test: $(HOST_BUILD)/tests/voice_dave_readd.o $(filter-out %/src/voice.o,$(VR_OBJ))
	@$(HOST_CC) -o $@ $^ $(HOST_DAVE_LINK) -lm $(HOST_LDFLAGS)
$(HOST_BUILD)/voice-stress-test: $(HOST_BUILD)/tests/voice_stress.o $(filter-out %/src/voice_audio.o,$(VR_OBJ))
	@$(HOST_CC) -o $@ $^ $(HOST_DAVE_LINK) -lm $(HOST_LDFLAGS)

voice-recovery: $(HOST_BUILD)/voice-recovery-test $(HOST_BUILD)/voice-dave-readd-test $(HOST_BUILD)/voice-stress-test
	./$(HOST_BUILD)/voice-recovery-test
	./$(HOST_BUILD)/voice-dave-readd-test
	./$(HOST_BUILD)/voice-stress-test
