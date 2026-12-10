SHELL := /bin/bash

SRV_DIR=$(shell dirname $(shell realpath $(firstword $(MAKEFILE_LIST))))
ifndef ROOT_DIR
$(error ROOT_DIR must be defined.)
endif

SDKMAN_DIR?=$(HOME)/.sdkman
MAKEFLAGS += --no-print-directory

REAL_DIR=$(shell realpath $(ROOT_DIR))
SERVER_DIR=$(ROOT_DIR)/server
SDKMAN_INIT=$(SDKMAN_DIR)/bin/sdkman-init.sh
SKDB_CMD=$(REAL_DIR)/target/host/release/skdb
SKDB_DATABASES=$(SRV_DIR)/build/dbs
SKGW_DIR=$(SERVER_DIR)/dev
SKDB_INIT=$(ROOT_DIR)/privacy/init.sql
SKGW_JAR=$(SKGW_DIR)/build/libs/dev.jar
SERVER_JAR=$(SRV_DIR)/build/server.jar

default: build

$(SKDB_DATABASES):
	@mkdir -p $(SKDB_DATABASES)

.PHONY: build_server
build_server: $(SKDB_DATABASES)
	@source $(SDKMAN_INIT) && cd $(SERVER_DIR) && \
		(gradle --console plain build :dev:jar :dev:testClasses > $(SKDB_DATABASES)/build_server.log 2>&1 || \
		{ cat $(SKDB_DATABASES)/build_server.log >&2; exit 1; })
	cp $(SKGW_JAR) $(SERVER_JAR)

.PHONY: start_server
start_server: $(SDKMAN_INIT) $(SKGW_DIR) $(SRV_DIR)/build/skdb.conf
	@mkdir -p $(SRV_DIR)/build
	$(SRV_DIR)/service_server.sh $(SDKMAN_DIR) $(SKGW_DIR) $(SRV_DIR)/build/skdb.conf $(SKDB_DATABASES) $(SERVER_JAR)

.PHONY: build
build: build_server $(SDKMAN_INIT) $(SKGW_DIR) $(SRV_DIR)/build/skdb.conf
	@mkdir -p $(SRV_DIR)/build
	$(SRV_DIR)/service_server.sh $(SDKMAN_DIR) $(SKGW_DIR) $(SRV_DIR)/build/skdb.conf $(SKDB_DATABASES) $(SERVER_JAR)

.PHONY: $(SRV_DIR)/build/skdb.conf
$(SRV_DIR)/build/skdb.conf: $(SKDB_DATABASES) $(SKDB_INIT)
	@echo "skdb_port=8110" > $(SRV_DIR)/build/skdb.conf
	@echo "skdb_databases=$(SKDB_DATABASES)" >> $(SRV_DIR)/build/skdb.conf
	@echo "skdb=$(SKDB_CMD)" >> $(SRV_DIR)/build/skdb.conf
	@echo "skdb_init=$(SKDB_INIT)" >> $(SRV_DIR)/build/skdb.conf
