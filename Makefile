
CXX := g++
CXXFLAGS := -std=c++23 -Wall -Wextra -Werror -g -O1
RELEASE_FLAGS := -std=c++23 -Wall -Wextra -O2
SANITIZERS := -fsanitize=address,undefined
TSAN_FLAGS := -fsanitize=thread
THREAD_FLAGS := -pthread

BUILD_DIR := build
COMMON_DIR := common
TEST_DIR := tests

.PHONY: all debug release tsan issuer switch client epoll-echo test test-codec test-frame-buffer test-epoll test-epoll-run clean

all: issuer switch client epoll-echo

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/issuer: issuer/main.cpp \
                     $(COMMON_DIR)/socket_utils.cpp \
                     $(COMMON_DIR)/frame_buffer.cpp \
                     $(COMMON_DIR)/codec.cpp \
                     $(COMMON_DIR)/socket_utils.hpp \
                     $(COMMON_DIR)/frame_buffer.hpp \
                     $(COMMON_DIR)/codec.hpp \
                     $(COMMON_DIR)/message.hpp | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(THREAD_FLAGS) -I$(COMMON_DIR) \
		issuer/main.cpp \
		$(COMMON_DIR)/socket_utils.cpp \
		$(COMMON_DIR)/frame_buffer.cpp \
		$(COMMON_DIR)/codec.cpp \
		-o $@

$(BUILD_DIR)/switch: switch/main.cpp \
                     $(COMMON_DIR)/socket_utils.cpp \
                     $(COMMON_DIR)/frame_buffer.cpp \
                     $(COMMON_DIR)/codec.cpp \
                     $(COMMON_DIR)/socket_utils.hpp \
                     $(COMMON_DIR)/frame_buffer.hpp \
                     $(COMMON_DIR)/codec.hpp \
                     $(COMMON_DIR)/message.hpp | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(THREAD_FLAGS) -I$(COMMON_DIR) \
		switch/main.cpp \
		$(COMMON_DIR)/socket_utils.cpp \
		$(COMMON_DIR)/frame_buffer.cpp \
		$(COMMON_DIR)/codec.cpp \
		-o $@

$(BUILD_DIR)/client: client/main.cpp \
                     $(COMMON_DIR)/socket_utils.cpp \
                     $(COMMON_DIR)/frame_buffer.cpp \
                     $(COMMON_DIR)/codec.cpp \
                     $(COMMON_DIR)/socket_utils.hpp \
                     $(COMMON_DIR)/frame_buffer.hpp \
                     $(COMMON_DIR)/codec.hpp \
                     $(COMMON_DIR)/message.hpp | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(THREAD_FLAGS) -I$(COMMON_DIR) \
		client/main.cpp \
		$(COMMON_DIR)/socket_utils.cpp \
		$(COMMON_DIR)/frame_buffer.cpp \
		$(COMMON_DIR)/codec.cpp \
		-o $@

$(BUILD_DIR)/epoll_echo: switch/epoll_echo.cpp \
                         $(COMMON_DIR)/frame_buffer.cpp \
                         $(COMMON_DIR)/frame_buffer.hpp \
                         $(COMMON_DIR)/codec.cpp \
                         $(COMMON_DIR)/codec.hpp \
                         $(COMMON_DIR)/message.hpp | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) -I$(COMMON_DIR) \
		switch/epoll_echo.cpp \
		$(COMMON_DIR)/frame_buffer.cpp \
		$(COMMON_DIR)/codec.cpp \
		-o $@

$(BUILD_DIR)/codec_test: $(TEST_DIR)/codec_test.cpp \
                         $(COMMON_DIR)/codec.cpp \
                         $(COMMON_DIR)/codec.hpp \
                         $(COMMON_DIR)/message.hpp | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(SANITIZERS) -fno-omit-frame-pointer -I$(COMMON_DIR) \
		$(TEST_DIR)/codec_test.cpp \
		$(COMMON_DIR)/codec.cpp \
		-o $@

$(BUILD_DIR)/frame_buffer_test: $(TEST_DIR)/frame_buffer_test.cpp \
                                $(COMMON_DIR)/frame_buffer.cpp \
                                $(COMMON_DIR)/frame_buffer.hpp \
                                $(COMMON_DIR)/codec.cpp \
                                $(COMMON_DIR)/codec.hpp \
                                $(COMMON_DIR)/message.hpp | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(SANITIZERS) -fno-omit-frame-pointer -I$(COMMON_DIR) \
		$(TEST_DIR)/frame_buffer_test.cpp \
		$(COMMON_DIR)/frame_buffer.cpp \
		$(COMMON_DIR)/codec.cpp \
		-o $@

$(BUILD_DIR)/epoll_echo_test: $(TEST_DIR)/epoll_echo_test.cpp | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(THREAD_FLAGS) \
		$(TEST_DIR)/epoll_echo_test.cpp \
		-o $@

debug: test

release: $(BUILD_DIR)/issuer $(BUILD_DIR)/switch $(BUILD_DIR)/client $(BUILD_DIR)/epoll_echo
	$(MAKE) clean-build-release

clean-build-release:
	$(CXX) $(RELEASE_FLAGS) $(THREAD_FLAGS) -I$(COMMON_DIR) \
		issuer/main.cpp $(COMMON_DIR)/socket_utils.cpp \
		$(COMMON_DIR)/frame_buffer.cpp $(COMMON_DIR)/codec.cpp \
		-o $(BUILD_DIR)/issuer

tsan: | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(TSAN_FLAGS) $(THREAD_FLAGS) -I$(COMMON_DIR) \
		switch/main.cpp $(COMMON_DIR)/socket_utils.cpp \
		$(COMMON_DIR)/frame_buffer.cpp $(COMMON_DIR)/codec.cpp \
		-o $(BUILD_DIR)/switch_tsan

issuer: $(BUILD_DIR)/issuer

switch: $(BUILD_DIR)/switch

client: $(BUILD_DIR)/client

epoll-echo: $(BUILD_DIR)/epoll_echo

test: test-codec test-frame-buffer test-epoll-run

test-codec: $(BUILD_DIR)/codec_test
	./$<

test-frame-buffer: $(BUILD_DIR)/frame_buffer_test
	./$<

test-epoll: $(BUILD_DIR)/epoll_echo_test
	./$<

test-epoll-run: $(BUILD_DIR)/epoll_echo $(BUILD_DIR)/epoll_echo_test
	@./$(BUILD_DIR)/epoll_echo & \
	server_pid=$$!; \
	trap 'kill $$server_pid 2>/dev/null || true' EXIT; \
	sleep 1; \
	./$(BUILD_DIR)/epoll_echo_test $$server_pid

clean:
	rm -rf $(BUILD_DIR)