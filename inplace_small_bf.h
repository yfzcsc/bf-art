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
#define LIBDIVIDE_AVX512
#include "libdivide/libdivide.h"

namespace bloom_filters {
  
class InplaceBlockedBF4BitAVX512 {
public:
    // Maximum number of blocks allowed for the Bloom Filter
    static constexpr uint64_t MAX_NUM_BLOCKS = (1ULL << 40);

    // Minimum number of bits that should be used in the Bloom Filter
    static constexpr uint64_t MIN_NUM_BITS = 512;  // Increased for AVX512

    static constexpr auto SIMD_ALIGNMENT = 64;
	static constexpr auto SIMD_BATCH_SIZE = 32;

  struct Data {
    uint32_t num_blocks;          // Number of blocks in the Bloom Filter
    uint32_t num_blocks_log;      // Log2 of the number of blocks (for optimization)
    uint32_t sector_num;
    uint32_t bpk;
    std::vector<uint32_t, AlignedAllocator<uint32_t, 64 << 20>> blocks;
  };

    libdivide::divider<uint32_t> fast_d;

    Data level0;

    explicit InplaceBlockedBF4BitAVX512(size_t n_key, uint64_t n_bits_per_key) {
      Data d;
      uint64_t min_bits = std::max<uint64_t>(MIN_NUM_BITS, n_key * n_bits_per_key);
      d.bpk = n_bits_per_key;
      d.num_blocks = (min_bits + 511) / 512;
      d.sector_num = 16 * d.num_blocks;
      
      d.blocks.resize(d.num_blocks << 4);
      levels.push_back(std::move(d));
      
      fast_d = libdivide::divider<uint32_t>(levels[0].sector_num);
    }
    
    template <int index>
    int _mm512_extract_epi32(__m512i target) const
    {
        return _mm512_cvtsi512_si32(_mm512_alignr_epi32(target, target, index));
    }

    static __m512i extract_odd_32bits(__m512i a, __m512i b) {
        // 构造索引表：从a取1,3,5,...15，从b取1,3,5,...15
        // 即索引为 a[1], a[3], ..., a[15], b[1], b[3], ..., b[15]
        __m512i index = _mm512_set_epi32(
            31, 29, 27, 25, 23, 21, 19, 17,
            15, 13, 11,  9,  7,  5,  3,  1
        );

        // 合并两个向量奇数位
        __m512i result = _mm512_permutex2var_epi32(a, index, b);
        return result;
    }
    static __m512i extract_even_32bits(__m512i a, __m512i b) {
        // 构造索引表：从a取1,3,5,...15，从b取1,3,5,...15
        // 即索引为 a[1], a[3], ..., a[15], b[1], b[3], ..., b[15]
        __m512i index = _mm512_setr_epi32(
            0,2,4,6,8,10,12,14,
            16,18,20,22,24,26,28,30
        );

        // 合并两个向量奇数位
        __m512i result = _mm512_permutex2var_epi32(a, index, b);
        return result;
    }

    inline void Insert16Keys(uint64_t* key) {
      alignas(64) uint64_t hashed_keys[16];
#pragma clang loop unroll(enable) vectorize(enable)
      for (int j = 0; j < 16; j++) {
        hashed_keys[j] = MurmurHash64(key[j]);
      }
      uint32_t* bf = levels[0].blocks.data();
      __m512i keys = _mm512_load_epi64(hashed_keys);
      __m512i keys2 = _mm512_load_epi64(hashed_keys + 8);

      __m512i id_data = extract_odd_32bits(keys, keys2);
      __m512i hash_data = extract_even_32bits(keys, keys2);
      __m512i block_id = GetBlockID0(id_data);
      
      __m512i data0 = _mm512_and_epi32(hash_data, _mm512_set1_epi32(31));
      __m512i data1 = _mm512_and_epi32(_mm512_srli_epi32(hash_data, 5), _mm512_set1_epi32(31));
      __m512i data2 = _mm512_and_epi32(_mm512_srli_epi32(hash_data, 10), _mm512_set1_epi32(31));
      __m512i mask0 = _mm512_sllv_epi32(_mm512_set1_epi32(1), data0);
      __m512i mask1 = _mm512_sllv_epi32(_mm512_set1_epi32(1), data1);
      __m512i mask2 = _mm512_sllv_epi32(_mm512_set1_epi32(1), data2);

      __m512i idx0 = block_id;
      __m512i idx1 = block_id ^ (_mm512_and_si512(_mm512_srli_epi32(hash_data, 15), _mm512_set1_epi32(15)));
      __m512i idx2 = block_id ^ (_mm512_and_si512(_mm512_srli_epi32(hash_data, 19), _mm512_set1_epi32(15)));
          
      #define FUCK(l)\
          {uint32_t* bucket0 = (uint32_t*)(bf + (_mm512_extract_epi32<l>(idx0)));\
          *bucket0 |= (_mm512_extract_epi32<l>(mask0));\
          uint32_t* bucket1 = (uint32_t*)(bf + (_mm512_extract_epi32<l>(idx1)));\
          *bucket1 |= (_mm512_extract_epi32<l>(mask1));\
          uint32_t* bucket2 = (uint32_t*)(bf + (_mm512_extract_epi32<l>(idx2)));\
          *bucket2 |= (_mm512_extract_epi32<l>(mask2));\
        }

      #define FUCK4(off) FUCK(0+off);FUCK(1+off);FUCK(2+off);FUCK(3+off);

      FUCK4(0);FUCK4(4);FUCK4(8);FUCK4(12);

      #undef FUCK4
      #undef FUCK
    }

    
    inline __m512i GetBlockID0(__m512i keys) {
      return _mm512_sub_epi32(keys, _mm512_mullo_epi32(_mm512_set1_epi32(levels[0].sector_num), keys / fast_d));
    }


    inline uint64_t Lookup16Keys(uint64_t* key) {
      alignas(64) uint64_t hashed_keys[16];
#pragma clang loop unroll(enable) vectorize(enable)
      for (int j = 0; j < 16; j++) {
        hashed_keys[j] = MurmurHash64(key[j]);
      }
      uint32_t* bf = levels[0].blocks.data();
      __m512i keys = _mm512_load_epi64(hashed_keys);
      __m512i keys2 = _mm512_load_epi64(hashed_keys + 8);

      __m512i id_data = extract_odd_32bits(keys, keys2);
      __m512i hash_data = extract_even_32bits(keys, keys2);
      __m512i block_id = GetBlockID0(id_data);

      
      __m512i idx0 = block_id;
      __m512i bucket_data0 = _mm512_i32gather_epi32(idx0, bf, 4);
      __m512i idx1 = block_id ^ (_mm512_and_si512(_mm512_srli_epi32(hash_data, 15), _mm512_set1_epi32(15)));
      __m512i bucket_data1 = _mm512_i32gather_epi32(idx1, bf, 4);
      __m512i idx2 = block_id ^ (_mm512_and_si512(_mm512_srli_epi32(hash_data, 19), _mm512_set1_epi32(15)));
      __m512i bucket_data2 = _mm512_i32gather_epi32(idx2, bf, 4);
      
      __m512i data0 = _mm512_and_epi32(hash_data, _mm512_set1_epi32(31));
      __m512i data1 = _mm512_and_epi32(_mm512_srli_epi32(hash_data, 5), _mm512_set1_epi32(31));
      __m512i data2 = _mm512_and_epi32(_mm512_srli_epi32(hash_data, 10), _mm512_set1_epi32(31));
      
      __m512i mask0 = _mm512_sllv_epi32(_mm512_set1_epi32(1), data0);
      __m512i mask1 = _mm512_sllv_epi32(_mm512_set1_epi32(1), data1);
      __m512i mask2 = _mm512_sllv_epi32(_mm512_set1_epi32(1), data2);
      
      __mmask16 result0 = _mm512_cmpeq_epi32_mask(mask0, _mm512_and_si512(mask0, bucket_data0));
      __mmask16 result1 = _mm512_cmpeq_epi32_mask(mask1, _mm512_and_si512(mask1, bucket_data1));
      __mmask16 result2 = _mm512_cmpeq_epi32_mask(mask2, _mm512_and_si512(mask2, bucket_data2));
      
      return ((uint64_t)result0 & result1 & result2);
    }

    void InsertOnce(uint64_t user_key) {
      uint64_t key = MurmurHash64(user_key);
      uint32_t block_id_data = key >> 32;
      uint32_t hash_data = key & (~0u);
      uint32_t block_id0 = block_id_data - block_id_data / fast_d * levels[0].sector_num;
      uint32_t block_id1 = block_id0 ^ (hash_data & 15);
      uint32_t block_id2 = block_id0 ^ (hash_data >> 4 & 15);
      uint32_t mask0 = 1 << (hash_data >> (8) & 31);
      uint32_t mask1 = 1 << (hash_data >> (8 + 5) & 31);
      uint32_t mask2 = 1 << (hash_data >> (8 + 10) & 31);
      
      uint32_t* bf = levels[0].blocks.data();
      bf[block_id0] |= mask0;
      bf[block_id1] |= mask1;
      bf[block_id2] |= mask2;
    }

    
    void InsertOnceHashed(uint64_t key) {
      uint32_t block_id_data = key >> 32;
      uint32_t hash_data = key & (~0u);
      uint32_t block_id0 = block_id_data - block_id_data / fast_d * levels[0].sector_num;
      uint32_t block_id1 = block_id0 ^ (hash_data & 15);
      uint32_t block_id2 = block_id0 ^ (hash_data >> 4 & 15);
      uint32_t mask0 = 1 << (hash_data >> (8) & 31);
      uint32_t mask1 = 1 << (hash_data >> (8 + 5) & 31);
      uint32_t mask2 = 1 << (hash_data >> (8 + 10) & 31);
      
      uint32_t* bf = levels[0].blocks.data();
      bf[block_id0] |= mask0;
      bf[block_id1] |= mask1;
      bf[block_id2] |= mask2;
    }

    bool inline LookupOnce(uint64_t user_key) {
      uint64_t key = MurmurHash64(user_key);
      uint32_t block_id_data = key >> 32;
      uint32_t hash_data = key & (~0u);
      uint32_t block_id0 = block_id_data - block_id_data / fast_d * levels[0].sector_num;
      uint32_t block_id1 = block_id0 ^ (hash_data & 15);
      uint32_t block_id2 = block_id0 ^ (hash_data >> 4 & 15);
      uint32_t mask0 = 1 << (hash_data >> (8) & 31);
      uint32_t mask1 = 1 << (hash_data >> (8 + 5) & 31);
      uint32_t mask2 = 1 << (hash_data >> (8 + 10) & 31);
      uint32_t* bf = levels[0].blocks.data();
      return (bf[block_id0] & mask0) && (bf[block_id1] & mask1) && (bf[block_id2] & mask2);
    }

    
    bool LookupOnceHashed(uint64_t key) {
      uint32_t block_id_data = key >> 32;
      uint32_t hash_data = key & (~0u);
      uint32_t block_id0 = block_id_data - block_id_data / fast_d * levels[0].sector_num;
      uint32_t block_id1 = block_id0 ^ (hash_data & 15);
      uint32_t block_id2 = block_id0 ^ (hash_data >> 4 & 15);
      uint32_t mask0 = 1 << (hash_data >> (8) & 31);
      uint32_t mask1 = 1 << (hash_data >> (8 + 5) & 31);
      uint32_t mask2 = 1 << (hash_data >> (8 + 10) & 31);
      uint32_t* bf = levels[0].blocks.data();
      return (bf[block_id0] & mask0) && (bf[block_id1] & mask1) && (bf[block_id2] & mask2);
    }

    void Prefetch(uint64_t key) {
      uint32_t block_id_data = key >> 32;
      uint32_t block_id0 = block_id_data - block_id_data / fast_d * levels[0].sector_num;
      uint32_t* bf = levels[0].blocks.data();
      _mm_prefetch((uint32_t*)(&bf[block_id0]), _MM_HINT_T0);

    }

    // void GetLookupHashedAddress(uint64_t key, uint32_t*& block_id0, uint32_t*& block_id1, uint32_t& mask0, uint32_t& mask1) {
    //   uint32_t block_id_data = key >> 32;
    //   uint32_t hash_data = key & (~0u);
    //   uint32_t* bf = levels[0].blocks.data();
    //   uint32_t id = (block_id_data - block_id_data / fast_d * levels[0].sector_num);
    //   block_id0 = bf + (id);
    //   block_id1 = bf + (id ^ (hash_data & 7));
    //   mask0 = 1 << (hash_data >> 3 & 31);
    //   mask1 = 1 << (hash_data >> 8 & 31);
    // }
    

    inline void Insert16HashedKeys(uint64_t* hashed_keys) {
      uint32_t* bf = levels[0].blocks.data();
      __m512i keys = _mm512_load_epi64(hashed_keys);
      __m512i keys2 = _mm512_load_epi64(hashed_keys + 8);

      __m512i id_data = extract_odd_32bits(keys, keys2);
      __m512i hash_data = extract_even_32bits(keys, keys2);
      __m512i block_id = GetBlockID0(id_data);
      
      __m512i data0 = _mm512_and_epi32(_mm512_srli_epi32(hash_data, 8), _mm512_set1_epi32(31));
      __m512i data1 = _mm512_and_epi32(_mm512_srli_epi32(hash_data, 8 + 5), _mm512_set1_epi32(31));
      __m512i data2 = _mm512_and_epi32(_mm512_srli_epi32(hash_data, 8 + 10), _mm512_set1_epi32(31));
      __m512i mask0 = _mm512_sllv_epi32(_mm512_set1_epi32(1), data0);
      __m512i mask1 = _mm512_sllv_epi32(_mm512_set1_epi32(1), data1);
      __m512i mask2 = _mm512_sllv_epi32(_mm512_set1_epi32(1), data2);

      __m512i idx0 = block_id;
      __m512i idx1 = block_id ^ (_mm512_and_si512(_mm512_srli_epi32(hash_data, 0), _mm512_set1_epi32(15)));
      __m512i idx2 = block_id ^ (_mm512_and_si512(_mm512_srli_epi32(hash_data, 4), _mm512_set1_epi32(15)));
          
      #define FUCK(l)\
          {uint32_t* bucket0 = (uint32_t*)(bf + (_mm512_extract_epi32<l>(idx0)));\
          *bucket0 |= (_mm512_extract_epi32<l>(mask0));\
          uint32_t* bucket1 = (uint32_t*)(bf + (_mm512_extract_epi32<l>(idx1)));\
          *bucket1 |= (_mm512_extract_epi32<l>(mask1));\
          uint32_t* bucket2 = (uint32_t*)(bf + (_mm512_extract_epi32<l>(idx2)));\
          *bucket2 |= (_mm512_extract_epi32<l>(mask2));\
        }

      #define FUCK4(off) FUCK(0+off);FUCK(1+off);FUCK(2+off);FUCK(3+off);

      FUCK4(0);FUCK4(4);FUCK4(8);FUCK4(12);

      #undef FUCK4
      #undef FUCK
    }

    

    inline uint64_t Lookup16HashedKeys(uint64_t* hashed_keys) {
      uint32_t* bf = levels[0].blocks.data();
      __m512i keys = _mm512_load_epi64(hashed_keys);
      __m512i keys2 = _mm512_load_epi64(hashed_keys + 8);

      __m512i id_data = extract_odd_32bits(keys, keys2);
      __m512i hash_data = extract_even_32bits(keys, keys2);
      __m512i block_id = GetBlockID0(id_data);
      
      __m512i idx0 = block_id;
      __m512i idx1 = block_id ^ (_mm512_and_si512(_mm512_srli_epi32(hash_data, 0), _mm512_set1_epi32(15)));
      __m512i idx2 = block_id ^ (_mm512_and_si512(_mm512_srli_epi32(hash_data, 4), _mm512_set1_epi32(15)));
      
      __m512i bucket_data0 = _mm512_i32gather_epi32(idx0, bf, 4);
      
      __m512i bucket_data1 = _mm512_i32gather_epi32(idx1, bf, 4);
      
      __m512i bucket_data2 = _mm512_i32gather_epi32(idx2, bf, 4);

      __m512i data0 = _mm512_and_epi32(_mm512_srli_epi32(hash_data, 8), _mm512_set1_epi32(31));
      __m512i data1 = _mm512_and_epi32(_mm512_srli_epi32(hash_data, 8 + 5), _mm512_set1_epi32(31));
      __m512i data2 = _mm512_and_epi32(_mm512_srli_epi32(hash_data, 8 + 10), _mm512_set1_epi32(31));
      __m512i mask0 = _mm512_sllv_epi32(_mm512_set1_epi32(1), data0);
      __m512i mask1 = _mm512_sllv_epi32(_mm512_set1_epi32(1), data1);
      __m512i mask2 = _mm512_sllv_epi32(_mm512_set1_epi32(1), data2);

      __mmask16 result0 = _mm512_cmpeq_epi32_mask(mask0, _mm512_and_si512(mask0, bucket_data0));
      __mmask16 result1 = _mm512_cmpeq_epi32_mask(mask1, _mm512_and_si512(mask1, bucket_data1));
      __mmask16 result2 = _mm512_cmpeq_epi32_mask(mask2, _mm512_and_si512(mask2, bucket_data2));
      
      return ((uint64_t)result0 & result1 & result2);
    }

    size_t GetSize() {
      return levels[0].num_blocks * 8 * 8 / 1024;
    }

public:

private:
    std::vector<Data> levels;
};

} // namespace bloom_filters