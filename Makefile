CXX = g++
CXXFLAGS = -std=c++17 -O2 -Wall -Wextra

TARGET = ximp
SOURCE = src/ximp.cpp
BUILD_DIR = build

all: $(TARGET)

$(TARGET): $(SOURCE)
	mkdir -p $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(SOURCE) -o $(BUILD_DIR)/$(TARGET)

clean:
	rm -rf $(BUILD_DIR)

install: $(TARGET)
	install -m 755 $(BUILD_DIR)/$(TARGET) /usr/local/bin/$(TARGET)

.PHONY: all clean install
