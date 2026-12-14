CXX ?= g++
PKGS = libadwaita-1 gtk4 hidapi-hidraw
CPPFLAGS += $(shell pkg-config --cflags $(PKGS))
CXXFLAGS ?= -O2 -Wall
LDLIBS += $(shell pkg-config --libs libadwaita-1 gtk4) $(shell pkg-config --variable=libdir hidapi-hidraw)/libhidapi-hidraw.a -l:libudev.so.1
phantom-nordic: Makefile app.cpp mouse.cpp mouse.hpp text_buffer.hpp
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -std=c++20 -pthread app.cpp mouse.cpp $(LDFLAGS) $(LDLIBS) -o $@
test: phantom-nordic
	./phantom-nordic --self-test
	./phantom-nordic --demo --check-hid
ui-test: phantom-nordic
	G_DEBUG=fatal-criticals timeout 30 xvfb-run -a ./phantom-nordic --ui-test
deb: test
	sh package.sh
clean:
	rm -f phantom-nordic
.PHONY: clean test ui-test deb
