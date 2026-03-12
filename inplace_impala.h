#pragma once

#include "base.h"

#include <cmath>
#include <cstddef>
#include <cstring>
#include <cstdint>
#include <bitset>
#include <iostream>
#include <vector>
#include <immintrin.h>  // For AVX512 operations

namespace bloom_filters {


class InplaceImpalaBlockedBF64BitAVX512 {
public:
    // Maximum number of blocks allowed for the Bloom Filter
    static constexpr uint64_t MAX_NUM_BLOCKS = (1ULL << 40);

    // Minimum number of bits that should be used in the Bloom Filter
    static constexpr uint64_t MIN_NUM_BITS = 512;  // Increased for AVX512

    static constexpr auto SIMD_ALIGNMENT = 64;
	static constexpr auto SIMD_BATCH_SIZE = 32;

    uint32_t num_blocks;          // Number of blocks in the Bloom Filter
    uint32_t num_blocks_log;      // Log2 of the number of blocks (for optimization)
    uint32_t sector_num;
    std::vector<uint32_t, AlignedAllocator<uint32_t, SIMD_ALIGNMENT>> blocks;


    explicit InplaceImpalaBlockedBF64BitAVX512(size_t n_key, uint64_t n_bits_per_key) {
      uint64_t min_bits = std::max<uint64_t>(MIN_NUM_BITS, n_key * n_bits_per_key);
      num_blocks = (min_bits + 511) / 512;
      sector_num = num_blocks;
     
      blocks.resize(num_blocks << 4);
      std::cout << "BF Size: " << num_blocks * 8 * 8 / 1024 << " KiB\n";   
    }

    
    static inline __m512i MakeMask(const uint32_t hash) {
        const __m512i ones = _mm512_set1_epi32(1);  // Set all bits to 1
        // 16 different hash constants for AVX512 (16 lanes)
        const __m512i rehash = _mm512_setr_epi32(
            0x47b6137bU, 0x44974d91U, 0x8824ad5bU, 0xa2b7289dU,
            0x705495c7U, 0x2df1424bU, 0x9efc4947U, 0x5c6bfb31U,
            0x838e34f9U, 0x6d3b7e45U, 0x4f2a8c73U, 0x91d5b2a7U,
            0x3c8e69d1U, 0x7f4a2c85U, 0x5e9b3f21U, 0xa1c67b93U
        );
        __m512i hash_data = _mm512_set1_epi32(hash);  // Load the hash into a ZMM register
        hash_data = _mm512_mullo_epi32(rehash, hash_data);  // Multiply hash by constants
        hash_data = _mm512_srli_epi32(hash_data, 27);  // Right shift to get top 5 bits
        return _mm512_sllv_epi32(ones, hash_data);  // Shift the ones to the positions of the hash bits
    }

    inline void Insert512(uint64_t key, uint32_t* bf, uint32_t block) {
      const __m512i mask = MakeMask(key >> 32);  // Generate the mask based on the key
      __m512i* bucket = &reinterpret_cast<__m512i*>(bf)[block];  // Access the appropriate bucket
      _mm512_store_si512(bucket, _mm512_or_si512(*bucket, mask));  // Perform the insert operation using OR
    }

    inline bool Lookup512(uint64_t key, uint32_t* bf, uint32_t block) const {
      const __m512i mask = MakeMask(key >> 32); 
      const __m512i bucket = _mm512_load_si512(bf + block * 16); 
      const __m512i and_result = _mm512_and_si512(bucket, mask);
      const __mmask16 test_result = _mm512_cmpeq_epi32_mask(and_result, mask);
      return (test_result == 0xFFFF) ? 1 : 0;
    }

    inline void Insert(size_t num) {
      for (uint32_t _i = 0; _i < num; _i += SIMD_BATCH_SIZE){
        uint64_t keys[SIMD_BATCH_SIZE];
  #pragma clang loop unroll(enable) vectorize(enable)
        for (int j = 0; j < SIMD_BATCH_SIZE; j++) {
          keys[j] = MurmurHash64(_i + j);
        }
  #pragma clang loop unroll(enable) 
        for (int j = 0; j < SIMD_BATCH_SIZE; j++) {
          Insert512(keys[j], blocks.data(), keys[j] & (num_blocks - 1));
        }
      }
    }

    
    inline void InsertOnce(uint64_t user_key) {
      uint64_t key = MurmurHash64(user_key);
      Insert512(key, blocks.data(), key & (num_blocks - 1));
    }

    inline bool LookupOnce(uint64_t user_key) {
      uint64_t key = MurmurHash64(user_key);
      return Lookup512(key, blocks.data(), key & (num_blocks - 1));
    }


    

    inline size_t Lookup(size_t num, uint64_t* key) {
      uint64_t fp_cnt = 0;
      for (uint32_t _i = 0; _i < num; _i += SIMD_BATCH_SIZE){
        alignas(64) uint64_t keys[SIMD_BATCH_SIZE];
  #pragma clang loop unroll(enable) vectorize(enable)
        for (int j = 0; j < SIMD_BATCH_SIZE; j++) {
          keys[j] = MurmurHash64(_i + j + num);
        }
        // #pragma clang unroll(32)
        // for (int j = 0; j < SIMD_BATCH_SIZE; j++) {
        //   fp_cnt += Lookup512(keys[j], blocks.data(), sector_num, keys[j] & (num_blocks - 1));
        // }
  #pragma clang loop unroll(enable)
        for (int j = 0; j < SIMD_BATCH_SIZE; j += 8) {
          auto bf = blocks.data();
          #define READ(X)\
          auto block##X = keys[j + X] & (num_blocks - 1);\
          const __m512i bucket##X = _mm512_load_si512(bf + block##X * 16);

          #define CALC(X)\
          const __m512i mask##X = MakeMask(key[j + X] >> 32); \
          const __m512i and_result##X = _mm512_and_si512(bucket##X, mask##X);\
          const __mmask16 test_result##X = _mm512_cmpeq_epi32_mask(and_result##X, mask##X);

          #define REPL8(FUNC) FUNC(0)FUNC(1)FUNC(2)FUNC(3)FUNC(4)FUNC(5)FUNC(6)FUNC(7)
          #define TEST_RESULT(X) +(test_result##X == 0xFFFF)

          READ(0)READ(1)READ(2)READ(3)READ(4)READ(5)READ(6)READ(7)
          CALC(0)CALC(1)CALC(2)CALC(3)CALC(4)CALC(5)CALC(6)CALC(7)
          fp_cnt += 0 TEST_RESULT(0)TEST_RESULT(1)TEST_RESULT(2)TEST_RESULT(3)TEST_RESULT(4)TEST_RESULT(5)TEST_RESULT(6)TEST_RESULT(7);
          
        }
      }
      // for (int j = 0; j < 64; j++) fp_cnt += fp_cnts[j];
      return fp_cnt;
    }


    size_t GetSize() {
      return blocks.size() * sizeof(uint32_t);
    }

    void PrintStat() {}
    
public:

private:
};

} // namespace bloom_filters