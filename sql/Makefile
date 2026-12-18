SHELL := /bin/bash

SKARGO_PROFILE?=release
SKARGO_JOBS?=4
export SKARGO_JOBS

# Opt-in one-shot compilation (e.g. SKARGO_ONE_SHOT=1 in ephemeral CI builds)
# to avoid creating throwaway state.db / ThinLTO caches; gated on `skargo
# build --help` so older toolchains without --one-shot degrade gracefully.
SKARGO_ONE_SHOT?=
skargo_one_shot=$(if $(filter 1,$(SKARGO_ONE_SHOT)),$$(skargo build --help 2>&1 | grep -q -- --one-shot && echo --one-shot))
skargo_profile_flag=$(if $(filter release,$(SKARGO_PROFILE)),--release)

GRADLE_FLAGS?=--console plain $(if $(CI),--no-daemon)

SCRIPT_DIR=$(shell dirname $(shell realpath $(firstword $(MAKEFILE_LIST))))
SKDB_CMD=$(SCRIPT_DIR)/target/host/$(SKARGO_PROFILE)/skdb
SKDB_SRCS=$(wildcard $(SCRIPT_DIR)/src/*) $(shell find $(SCRIPT_DIR)/../skiplang/prelude/src -name '*.sk') $(wildcard $(SCRIPT_DIR)/../skiplang/skdate/src/*) $(wildcard $(SCRIPT_DIR)/../skiplang/skjson/src/*) $(wildcard $(SCRIPT_DIR)/../skiplang/sqlparser/src/*)
TEST_BUILD_DIR=$(SCRIPT_DIR)/ts/tests/build
SKDB_DATABASES=$(TEST_BUILD_DIR)/dbs
SERVER_JAR=$(TEST_BUILD_DIR)/server.jar
SKDB_CONF=$(TEST_BUILD_DIR)/skdb.conf

.PHONY: check-src
check-src: build
	../bin/cd_sh .. "npm run lint -w skdb"

.PHONY: check-tests
check-tests: build
	../bin/cd_sh .. "npm run lint -w skdb-tests"

.PHONY: check-all
check-all: check-src check-tests

.PHONY: install-npm
install-npm:
#	install-all-no-native only for its side effect of installing skdb/skdb-tests'
#	npm deps (NPM_WORKSPACES excludes sql, so this is the target that covers them);
#	nothing under sql/ links libskipruntime, so skip building it.
	${MAKE} -C ../skipruntime-ts install-all-no-native

.PHONY: build-ts
build-ts: install-npm
	mkdir -p target/wasm-lib
	../bin/cd_sh .. "npm run build -w skdb -w skdb-tests"

.PHONY: install-playwright
install-playwright: install-npm
	cd ts/tests && npx playwright install chromium firefox

.PHONY: build
build: build-ts

.PHONY: clean
clean:
	rm -rf ./ts/dist ./ts/playwright-report ./ts/test-results ./ts/tests/build
	cd .. && make clean

.PHONY: install-test
install-test:
	${MAKE} -j2 build-ts install-playwright

$(SKDB_CMD): $(SKDB_SRCS)
	cd $(SCRIPT_DIR) && skargo build $(skargo_one_shot) --jobs $(SKARGO_JOBS) $(skargo_profile_flag) --bin skdb

.PHONY: build-native
build-native: $(SKDB_CMD)

.PHONY: $(SKDB_CONF)
$(SKDB_CONF):
	@mkdir -p $(SKDB_DATABASES)
	@printf 'skdb_port=8110\nskdb_databases=%s\nskdb=%s\nskdb_init=%s\n' \
		"$(SKDB_DATABASES)" "$(SKDB_CMD)" "$(SCRIPT_DIR)/privacy/init.sql" > $@

.PHONY: build-server
build-server: $(SKDB_CONF)
	@if [ -n "$$SKIP_NATIVE_BUILDS_IF_PRESENT" ] && [ -f server/dev/build/libs/dev.jar ]; then \
		echo "server/dev/build/libs/dev.jar present; skipping gradle build (SKIP_NATIVE_BUILDS_IF_PRESENT)"; \
	else \
		command -v java >/dev/null 2>&1 || { \
			echo "error: java (JDK 21+) is required on PATH to build/run the SKDB dev server" >&2; \
			exit 1; \
		}; \
		gradle_cmd=$$(command -v gradle || echo "./gradlew"); \
		cd server && \
			("$$gradle_cmd" $(GRADLE_FLAGS) :dev:jar > $(SKDB_DATABASES)/build_server.log 2>&1 || \
			{ cat $(SKDB_DATABASES)/build_server.log >&2; exit 1; }); \
	fi
	cp server/dev/build/libs/dev.jar $(SERVER_JAR)

.PHONY: run-test
run-test:
	${MAKE} -j2 build-native build-server
	cd ts/tests && SKDB_TEST_SERVERS=all ./run-playwright.sh

# Overlap the independent build tracks (wasm32 lib + TS + Playwright, native
# skdb binary, and Kotlin dev server jar) before Playwright starts the static
# and JVM servers via webServer and tears them down on exit. The wasm32 build
# uses --target-dir=../target/wasm-lib so it never races with the native build.
.PHONY: test
test:
	${MAKE} -j4 build-ts install-playwright build-native build-server
	cd ts/tests && SKDB_TEST_SERVERS=all ./run-playwright.sh

.PHONY: test-client-node
test-client-node: install-test
	cd ts/tests && npx playwright test --reporter=line node.play.ts

.PHONY: test-client-browser
test-client-browser: install-test
	cd ts/tests && npx playwright test --reporter=line browser.play.ts

.PHONY: test-client
test-client: install-test
	cd ts/tests && npx playwright test --reporter=line browser.play.ts node.play.ts

.PHONY: test-server
test-server:
	${MAKE} -j4 build-ts install-playwright build-native build-server
	cd ts/tests && SKDB_TEST_SERVERS=server npx playwright test --reporter=line --timeout=60000 node.play.server.ts

.PHONY: test-mux-node
test-mux-node:
	${MAKE} -j3 build-ts install-playwright build-server
	cd ts/tests && SKDB_TEST_SERVERS=mux npx playwright test --reporter=line node.play.mux.ts

.PHONY: test-mux-browser
test-mux-browser:
	${MAKE} -j3 build-ts install-playwright build-server
	cd ts/tests && SKDB_TEST_SERVERS=mux npx playwright test --reporter=line browser.play.mux.ts

.PHONY: test-mux
test-mux:
	${MAKE} -j3 build-ts install-playwright build-server
	cd ts/tests && SKDB_TEST_SERVERS=mux npx playwright test --reporter=line browser.play.mux.ts node.play.mux.ts
