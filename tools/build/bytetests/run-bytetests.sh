#!/bin/bash
# Builds and runs ovl14_bytes.c against the WSL mirror's host core objects (same link as core-data-test),
# without touching the repo: the test source goes into the mirror only, the rule comes from extra.mk.
set -e
export PATH="$HOME/dcord-build/shim:$PATH"; export GIT_COMMIT="${GIT_COMMIT:?set GIT_COMMIT to the build stamp (the buildNN.sh script exports it)}"
R="$(cd "$(dirname "$0")" && pwd)"
L="${DCORD_MIRROR:-$HOME/dcord-build/dcord-develop}"; cd $L
cp $R/ovl14_bytes.c tests/ovl14_bytes.c
cat > /tmp/ovl14-extra.mk <<'EOF'
$(HOST_BUILD)/ovl14-bytes-test: $(HOST_BUILD)/tests/ovl14_bytes.o $(filter-out $(HOST_BUILD)/src/main.o,$(HOST_OBJ))
	@mkdir -p $(@D)
	@$(HOST_CC) -o $@ $^ $(HOST_DAVE_LINK) -lm $(HOST_LDFLAGS)
EOF
make -f Makefile -f /tmp/ovl14-extra.mk build/host/ovl14-bytes-test
rm -f tests/ovl14_bytes.c
./build/host/ovl14-bytes-test
