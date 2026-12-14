CC      := gcc
CFLAGS  := -O2 -Wall -Wextra -Werror
BIN_DIR := bin

TARGETS := \
	$(BIN_DIR)/intrusive_list \
	$(BIN_DIR)/fork_zombie_obs \
	$(BIN_DIR)/vma_and_pagefault \
	$(BIN_DIR)/fd_file_inode_share \
	$(BIN_DIR)/raw_syscall_obs

.PHONY: all test clean

all: $(TARGETS)

$(BIN_DIR):
	mkdir -p $(BIN_DIR)

$(BIN_DIR)/intrusive_list: ch00/intrusive_list.c | $(BIN_DIR)
	$(CC) $(CFLAGS) -o $@ $<

$(BIN_DIR)/fork_zombie_obs: ch02/fork_zombie_obs.c | $(BIN_DIR)
	$(CC) $(CFLAGS) -o $@ $<

$(BIN_DIR)/vma_and_pagefault: ch04/vma_and_pagefault.c | $(BIN_DIR)
	$(CC) $(CFLAGS) -o $@ $<

$(BIN_DIR)/fd_file_inode_share: ch08/fd_file_inode_share.c | $(BIN_DIR)
	$(CC) $(CFLAGS) -o $@ $<

$(BIN_DIR)/raw_syscall_obs: ch13/raw_syscall_obs.c | $(BIN_DIR)
	$(CC) $(CFLAGS) -o $@ $<

test: all
	@echo "=========================================="
	@echo "Running all zero-setup kernel observations"
	@echo "=========================================="
	@for bin in $(TARGETS); do \
		echo "\n>>> Running $$bin"; \
		./$$bin || exit 1; \
	done
	@echo "\n=========================================="
	@echo "All 5 example observations PASSED!"
	@echo "=========================================="

clean:
	rm -rf $(BIN_DIR)
