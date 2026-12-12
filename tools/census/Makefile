CFLAGS ?= -O2 -g -std=c17 -D_DEFAULT_SOURCE -Wall -Wextra
census: census.c
	$(CC) $(CFLAGS) $$(pkg-config --cflags capstone) -o $@ $< $$(pkg-config --libs capstone)
test: census
	python3 test_census.py ./census
.PHONY: test
