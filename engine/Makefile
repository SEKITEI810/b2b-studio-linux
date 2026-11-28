CXX ?= g++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra -pthread
PKG_CONFIG ?= pkg-config

# PipeWire is optional: with libpipewire-0.3 dev files present the
# PipeWire backend is compiled in; without them its factory is a stub
# and the backend chain falls back to ALSA/null.
PW_CFLAGS := $(shell $(PKG_CONFIG) --cflags libpipewire-0.3 2>/dev/null)
PW_LIBS := $(shell $(PKG_CONFIG) --libs libpipewire-0.3 2>/dev/null)
ifneq ($(PW_LIBS),)
CXXFLAGS += -DHAVE_PIPEWIRE $(PW_CFLAGS)
endif

# ALSA is likewise optional: with the alsa dev files present the ALSA
# backend and mic capture are compiled in and -lasound is linked;
# without them their factories are stubs and the null backend remains.
ALSA_CFLAGS := $(shell $(PKG_CONFIG) --cflags alsa 2>/dev/null)
ALSA_LIBS := $(shell $(PKG_CONFIG) --libs alsa 2>/dev/null)
ifeq ($(ALSA_LIBS),)
# pkg-config may be absent while the headers/lib are installed.
ifeq ($(wildcard /usr/include/alsa/asoundlib.h),/usr/include/alsa/asoundlib.h)
ALSA_LIBS := -lasound
endif
endif
ifneq ($(ALSA_LIBS),)
CXXFLAGS += -DHAVE_ALSA $(ALSA_CFLAGS)
endif

# WebRTC audio processing is likewise optional: with
# libwebrtc-audio-processing-dev present the mic path uses the WebRTC
# APM (AEC + noise suppression); without it a built-in NLMS AEC is
# used instead (src/aec.hpp).
WEBRTC_CFLAGS := $(shell $(PKG_CONFIG) --cflags webrtc-audio-processing 2>/dev/null)
WEBRTC_LIBS := $(shell $(PKG_CONFIG) --libs webrtc-audio-processing 2>/dev/null)
ifneq ($(WEBRTC_LIBS),)
CXXFLAGS += -DHAVE_WEBRTC_APM $(WEBRTC_CFLAGS)
endif

SRCS := src/main.cpp src/backend_null.cpp src/backend_alsa.cpp src/backend_pw.cpp
HDRS := src/json.hpp src/backend.hpp src/graph.hpp src/mic.hpp src/dsp.hpp src/aec.hpp

b2b-engine: $(SRCS) $(HDRS)
	$(CXX) $(CXXFLAGS) -o $@ $(SRCS) $(ALSA_LIBS) $(PW_LIBS) $(WEBRTC_LIBS)

.PHONY: clean test
clean:
	rm -f b2b-engine

test: b2b-engine
	python3 tests/test_protocol.py ./b2b-engine
	python3 tests/test_graph.py ./b2b-engine
	python3 tests/test_automation.py ./b2b-engine
	python3 tests/test_jog.py ./b2b-engine
	python3 tests/test_fx.py ./b2b-engine
	python3 tests/test_mt.py ./b2b-engine
	python3 tests/test_bulk.py ./b2b-engine
	python3 tests/test_resample.py ./b2b-engine
