# Makefile for ATLAS ITkPixV2 (RD53C) C++ & CERN ROOT Analytics Engine

CXX      ?= g++
CXXFLAGS ?= -O3 -Wall -Wextra

ifeq ($(OS),Windows_NT)
  EXE := .exe
  RM  := del /Q /F
else
  EXE :=
  RM  := rm -f
endif

FAST_STATS_BIN     := itk_fast_stats$(EXE)
ROOT_EXTRACTOR_BIN := itk_root_extractor$(EXE)

ROOT_CONFIG := $(shell command -v root-config 2>/dev/null)

.PHONY: all fast_stats root_extractor clean

all: fast_stats
ifneq ($(ROOT_CONFIG),)
	$(MAKE) root_extractor
else
	@echo "[INFO] root-config not found; built standalone $(FAST_STATS_BIN). Install CERN ROOT to also build $(ROOT_EXTRACTOR_BIN)."
endif

fast_stats: $(FAST_STATS_BIN)

$(FAST_STATS_BIN): itk_fast_stats.cpp itk_bin_format.h
	$(CXX) -std=c++14 $(CXXFLAGS) -o $@ itk_fast_stats.cpp

root_extractor: $(ROOT_EXTRACTOR_BIN)

$(ROOT_EXTRACTOR_BIN): itk_root_extractor.cpp itk_bin_format.h
	$(CXX) -std=c++17 $(CXXFLAGS) $$(root-config --cflags) -o $@ itk_root_extractor.cpp $$(root-config --libs)

clean:
	$(RM) $(FAST_STATS_BIN) $(ROOT_EXTRACTOR_BIN)
