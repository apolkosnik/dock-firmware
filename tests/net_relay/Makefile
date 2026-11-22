# Host-side test of the Ethernet frame relay's packet logic: make -C tests/net_relay
ROOT := ../..
CXX ?= g++
CXXFLAGS ?= -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all
BUILD := build

.PHONY: test clean

test: $(BUILD)/test_net_relay
	./$(BUILD)/test_net_relay

$(BUILD)/test_net_relay: test_net_relay.cpp $(ROOT)/include/net/net_relay.h
	mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -I$(ROOT)/include -o $@ test_net_relay.cpp

clean:
	rm -rf $(BUILD)
