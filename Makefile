CC=clang
CXX=clang++
LD=clang
PREFIX=/usr/local
LIBDIR=$(PREFIX)/lib
INCLUDEDIR=$(PREFIX)/include
CFLAGS=-g -std=c99 -D_GNU_SOURCE -Wall -Werror -O3
CXXFLAGS=-g -Wall -Wextra -O3 -march=native -mavx512f --std=c++17
SHCFLAGS=$(CFLAGS) -fPIC
SHLINKFLAGS=-shared

all:	perf

libart.o: libart/art.c
	$(CXX) $(CXXFLAGS) -o $@ -c $<


hot.o: hot.cpp hot.h
	g++ $(CXXFLAGS) -o $@ -c $<  -I"indexes/hot/libs/hot/single-threaded/include" -I"indexes/hot/libs/hot/commons/include" -I"indexes/hot/libs/idx/content-helpers/include"

perf:	perf.cpp libart.o inplace_impala.h inplace_small_bf.h bf_trie.h base.h libart/art.h
	$(CXX) $(CXXFLAGS) -o $@ $< libart.o hot.o -lpapi -lxxhash -L"./xxHash" -ltcmalloc

	