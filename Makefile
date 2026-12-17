PROJ_DIR := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))
EXT_NAME=x12_scanner
EXT_CONFIG=$(PROJ_DIR)extension_config.cmake

CI_TOOLS_DIR ?= $(PROJ_DIR)extension-ci-tools
include $(CI_TOOLS_DIR)/makefiles/duckdb_extension.Makefile

.PHONY: editor
editor: clangd
	cmake -E copy_if_different .cache/clangd/debug/compile_commands.json .cache/clangd/compile_commands.json
