# SPDX-License-Identifier: MIT
#
#   make test      host tests of both cores
#   make compare   check that the C and Rust cores compute the same samples
#   make m4        build both cores for the Cortex-M4
#   make clean

BUILD := build

.PHONY: test compare m4 clean

test:
	$(MAKE) -C c test
	cd rust && cargo test --release

# Both test suites print a checksum of the outputs of each scenario
compare:
	@mkdir -p $(BUILD)
	$(MAKE) -s -C c build/test_core
	c/build/test_core | grep checksum | sort > $(BUILD)/checksum-c.txt
	cd rust && cargo test --release -q -- --nocapture --test-threads=1 2>/dev/null \
		| grep checksum | sort > ../$(BUILD)/checksum-rust.txt
	diff -u $(BUILD)/checksum-c.txt $(BUILD)/checksum-rust.txt
	@echo "C and Rust cores: same outputs ($$(wc -l < $(BUILD)/checksum-c.txt) checksums)"

m4:
	$(MAKE) -C c m4
	cd rust && cargo build --release -p ons-core --target thumbv7em-none-eabihf

clean:
	$(MAKE) -C c clean
	cd rust && cargo clean
	rm -f $(BUILD)/checksum-c.txt $(BUILD)/checksum-rust.txt
