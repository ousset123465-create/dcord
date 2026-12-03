# The USB scan's timing (tests/usb_scan.c), and Settings > Voice: the USB audio rows and the microphone
# test (tests/mic_test.cpp). Included by the Makefile.
$(HOST_BUILD)/usb-scan-test: tests/usb_scan.c src/usb_scan.h
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_CFLAGS) -Werror -o $@ $< -lpthread $(HOST_LDFLAGS)

$(HOST_BUILD)/mic-test: tests/mic_test.cpp app/src/screens/settings.cpp app/src/screens/settings.hpp app/src/discord/mic_test.hpp app/src/discord/call_devices.hpp app/src/discord/model.hpp src/audio_route.h src/settings_help.h $(AUDIO_SETTINGS_TEST_SUPPORT)
	@mkdir -p $(@D)
	$(CXX) $(HOST_LDFLAGS) $(HOST_CXXFLAGS) -std=c++20 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -ffunction-sections -fdata-sections \
		-Iapp/src -Wl,--gc-sections -o $@ $< $(AUDIO_SETTINGS_TEST_SUPPORT)
