# The DAVE group behind the call (tests/voice_dave_commit.c) and a watched Go Live (tests/stream_dave_commit.c),
# with the real libdave; they fail when it was built without tools/dave/patches. Included by the Makefile.
#   make dave-commit      both, with their output
.PHONY: dave-commit
DC_SENDER := $(HOST_BUILD)/tests/dave/external_sender.o $(HOST_BUILD)/tests/dave/external_sender_wrapper.o
$(DC_SENDER): $(HOST_BUILD)/%.o: %.cpp tests/dave/external_sender.h tests/dave/external_sender_wrapper.h
	@mkdir -p $(@D)
	@$(CXX) $(HOST_CXXFLAGS) -std=c++17 -Wall -I$(DAVE_HOST)/include -I$(DAVE_HOST)/include/mlspp -Itests/dave -c $< -o $@
$(HOST_BUILD)/tests/voice_dave_commit.o: src/voice.c src/dave_fail.h tests/dave/group.h | build/build_config.h
$(HOST_BUILD)/tests/stream_dave_commit.o: src/stream.c src/dave_fail.h tests/dave/group.h | build/build_config.h
$(HOST_BUILD)/voice-dave-commit-test: $(HOST_BUILD)/tests/voice_dave_commit.o $(DC_SENDER) $(filter-out %/src/voice.o,$(VR_OBJ))
	@$(HOST_CC) -o $@ $^ $(HOST_DAVE_LINK) -lm $(HOST_LDFLAGS)
$(HOST_BUILD)/stream-dave-commit-test: $(HOST_BUILD)/tests/stream_dave_commit.o $(DC_SENDER) $(filter-out %/src/stream.o %/src/main.o,$(HOST_OBJ))
	@$(HOST_CC) -o $@ $^ $(HOST_DAVE_LINK) -lm $(HOST_LDFLAGS)

dave-commit: $(HOST_BUILD)/voice-dave-commit-test $(HOST_BUILD)/stream-dave-commit-test
	./$(HOST_BUILD)/voice-dave-commit-test
	./$(HOST_BUILD)/stream-dave-commit-test
