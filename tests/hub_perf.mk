# The Hub on a big server: checks and timings. Included by the Makefile.
#   make hub-perf      tests/hub_perf.cpp (make test runs it too) and the core's resolver (tests/gateway.c)
#   make hub-bench     timings (-O2): the Hub, then the core's tree
#   ... hub-bench HUB_SRC=/path/to/another/checkout     the Hub's of another revision's app/src
HUB_SRC ?= .
HUB_PERF_SUPPORT := $(addprefix $(HUB_SRC)/app/src/,screens/draw.cpp ui/glyphs.cpp ui/widgets.cpp ui/theme.cpp \
	gfx/draw_list.cpp gfx/font.cpp gfx/triangulate.cpp discord/sample.cpp discord/emoji.cpp)
HUB_PERF_FLAGS := -std=c++20 -g -ffunction-sections -fdata-sections -I$(HUB_SRC)/app/src -Wl,--gc-sections
HUB_MEMBERS ?= 250

.PHONY: hub-perf hub-bench
$(HOST_BUILD)/hub-perf-test: tests/hub_perf.cpp $(HUB_PERF_SUPPORT) app/src/screens/hub.cpp app/src/screens/hub.hpp \
		app/src/screens/hub_model.hpp app/src/screens/hub_view.hpp app/src/discord/self_profile.hpp
	@mkdir -p $(@D)
	$(CXX) $(HOST_LDFLAGS) $(HOST_CXXFLAGS) $(HUB_PERF_FLAGS) -O1 -Wall -Wextra -Wno-unknown-pragmas \
		-Wno-missing-field-initializers $(HOST_LEGACY_ASAN) -o $@ tests/hub_perf.cpp $(HUB_PERF_SUPPORT)

hub-perf: $(HOST_BUILD)/hub-perf-test $(HOST_BUILD)/gateway-test
	./$(HOST_BUILD)/hub-perf-test app/assets/fonts
	./$(HOST_BUILD)/gateway-test

$(HOST_BUILD)/chat-bench: $(HOST_BUILD)/tests/chat_bench.o $(filter-out $(HOST_BUILD)/src/main.o,$(HOST_OBJ))
	@$(HOST_CC) -o $@ $^ $(HOST_DAVE_LINK) -lm $(HOST_LDFLAGS)

hub-bench: $(HOST_BUILD)/chat-bench
	python3 -I tests/hub_avatar.py $(HOST_BUILD)/hub-avatar.png
	$(CXX) $(HUB_PERF_FLAGS) -O2 -w -o $(HOST_BUILD)/hub-bench tests/hub_bench.cpp $(HUB_PERF_SUPPORT)
	./$(HOST_BUILD)/hub-bench app/assets/fonts $(HOST_BUILD)/hub-avatar.png $(HUB_MEMBERS) 1500
	./$(HOST_BUILD)/chat-bench $(HUB_MEMBERS)
