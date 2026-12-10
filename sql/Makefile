SHELL := /bin/bash

SKARGO_PROFILE?=release
SKARGO_JOBS?=4
export SKARGO_JOBS

SCRIPT_DIR=$(shell dirname $(shell realpath $(firstword $(MAKEFILE_LIST))))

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
	../bin/cd_sh .. "npm run build -w skdb -w skdb-tests"

.PHONY: install-playwright
install-playwright: install-npm
	cd ts/tests && npx playwright install chromium firefox

.PHONY: build
build: build-ts

.PHONY: clean
clean:
	rm -rf ./ts/dist ./ts/playwright-report ./ts/test-results 
	cd .. && make clean

.PHONY: install-test
install-test:
	${MAKE} -j2 build-ts install-playwright

.PHONY: install-service-deps
install-service-deps:
	mkdir -p target/wasm-lib
	cd ts/tests && ${MAKE} ROOT_DIR=${SCRIPT_DIR} -f service_common.mk install-deps

.PHONY: build-native
build-native:
	cd ts/tests && ${MAKE} ROOT_DIR=${SCRIPT_DIR} -f service_common.mk build-skdb

.PHONY: build-server
build-server:
	cd ts/tests && ${MAKE} ROOT_DIR=${SCRIPT_DIR} -f service_server.mk build_server

.PHONY: start-server
start-server:
	cd ts/tests && ${MAKE} ROOT_DIR=${SCRIPT_DIR} -f service_server.mk start_server

.PHONY: start-mux
start-mux:
	cd ts/tests && ${MAKE} ROOT_DIR=${SCRIPT_DIR} -f service_mux.mk

.PHONY: run-test
run-test: install-service-deps
	${MAKE} -j2 build-native build-server
	${MAKE} -j2 start-server start-mux
	cd ts/tests && ./run-playwright.sh

# Overlap the independent build tracks (wasm32 lib + TS + Playwright, native
# skdb binary, and Kotlin server jar) before starting the backend services in
# parallel and running Playwright. The wasm32 build uses --target-dir=../target/wasm-lib
# so it never races with the native build's sql/target/host/release/skdb.
.PHONY: test
test: install-service-deps
	${MAKE} -j4 build-ts install-playwright build-native build-server
	${MAKE} -j2 start-server start-mux
	cd ts/tests && ./run-playwright.sh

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
test-server: install-service-deps
	${MAKE} -j4 build-ts install-playwright build-native build-server
	${MAKE} start-server
	cd ts/tests && npx playwright test --reporter=line --timeout=60000 node.play.server.ts

.PHONY: test-mux-node
test-mux-node: install-service-deps
	${MAKE} -j3 build-ts install-playwright build-server
	${MAKE} start-mux
	cd ts/tests && npx playwright test --reporter=line node.play.mux.ts

.PHONY: test-mux-browser
test-mux-browser: install-service-deps
	${MAKE} -j3 build-ts install-playwright build-server
	${MAKE} start-mux
	cd ts/tests && npx playwright test --reporter=line browser.play.mux.ts

.PHONY: test-mux
test-mux: install-service-deps
	${MAKE} -j3 build-ts install-playwright build-server
	${MAKE} start-mux
	cd ts/tests && npx playwright test --reporter=line browser.play.mux.ts node.play.mux.ts
