
#include <bits/stdc++.h>
#include <immintrin.h>
#include "parallel-hashmap/parallel_hashmap/phmap.h"
#include "inplace_impala.h"
#include "inplace_small_bf.h"
#include "cuckoofilter.h"
#include "libart/art.h"
#define XXH_INLINE_ALL
#include "xxHash/xxhash.h"
#include <papi.h>
#include "hot.h"

using phmap::flat_hash_map;
using phmap::parallel_flat_hash_map;
using bloom_filters::InplaceImpalaBlockedBF64BitAVX512;
using bloom_filters::InplaceBlockedBF4BitAVX512;
using bloom_filters::CuckooFilter64;
constexpr uint64_t kCommonBatchSize = 1024;

class StopWatch {
 public:
  StopWatch() { start_ = std::chrono::system_clock::now(); start_cycle_ = __rdtsc(); }
  double GetTimeInSeconds() {
    auto end = std::chrono::system_clock::now();
    std::chrono::duration<double> diff = end - start_;
    return diff.count();
  }
  void Reset() { start_ = std::chrono::system_clock::now(); start_cycle_ = __rdtsc(); }

  uint64_t GetTimeInCycles() {
    return __rdtsc() - start_cycle_;
  } 

 private:
  std::chrono::time_point<std::chrono::system_clock> start_;
  uint64_t start_cycle_;
};

class PAPIHelper {
  public:
   PAPIHelper() {
  	int retval = PAPI_library_init(PAPI_VER_CURRENT);
    (void)retval;
  }
   void Init() {
    eset = PAPI_NULL;
    PAPI_create_eventset(&eset);
    #define ADD(NAME) {int event_code=0;int eval=PAPI_event_name_to_code(NAME, &event_code);eval=PAPI_add_event(eset, event_code);(void)eval;}
    ADD("PERF_COUNT_HW_CACHE_LL:ACCESS");
    ADD("PERF_COUNT_HW_CACHE_LL:MISS");
    ADD("MEM_LOAD_RETIRED:L3_HIT");
    ADD("MEM_LOAD_RETIRED:L3_MISS");
    #undef ADD
   }
   void Start() {
    PAPI_start(eset);
   }
   void Stop() {
	  long long values[10] = {0};
    PAPI_stop(eset, values);
    PAPI_cleanup_eventset(eset);
    PAPI_destroy_eventset(&eset);
    std::cout << "PAPI Result: ";
    for (uint64_t i = 0; i < 4; i++) {
      std::cout << values[i] << ", ";
    }
    std::cout << std::endl;
   }
   int eset;
};

class PAPIMonitor {
  public:
    PAPIHelper pa;
    PAPIMonitor() {
      pa.Init();
      pa.Start();
    }
    ~PAPIMonitor() {
      pa.Stop();
    }
};

/* Our hash function is MurmurHash2, 64 bit version.
 * It was modified for Redis in order to provide the same result in
 * big and little endian archs (endian neutral). */
uint64_t MurmurHash64A (const void * key, int len, unsigned int seed) {
    const uint64_t m = 0xc6a4a7935bd1e995;
    const int r = 47;
    uint64_t h = seed ^ (len * m);
    const uint8_t *data = (const uint8_t *)key;
    const uint8_t *end = data + (len-(len&7));

    while(data != end) {
        uint64_t k;

        k = *((uint64_t*)data);

        k *= m;
        k ^= k >> r;
        k *= m;
        h ^= k;
        h *= m;
        data += 8;
    }

    switch(len & 7) {
    case 7: h ^= (uint64_t)data[6] << 48; /* fall-thru */
    case 6: h ^= (uint64_t)data[5] << 40; /* fall-thru */
    case 5: h ^= (uint64_t)data[4] << 32; /* fall-thru */
    case 4: h ^= (uint64_t)data[3] << 24; /* fall-thru */
    case 3: h ^= (uint64_t)data[2] << 16; /* fall-thru */
    case 2: h ^= (uint64_t)data[1] << 8; /* fall-thru */
    case 1: h ^= (uint64_t)data[0];
            h *= m; /* fall-thru */
    };

    h ^= h >> r;
    h *= m;
    h ^= h >> r;
    return h;
}

uint64_t MurmurHash64_8B (uint64_t key, int len) {
  uint64_t k = key;
  k &= (len < 8 ? (1ull << (uint64_t(len) * 8)) - 1 : ~0ULL);
  return bloom_filters::MurmurHash64(k);
}

uint64_t MurmurHash64_VL_New (const void * _key, int len) {
  const char* key = (const char*)(_key);
  uint64_t h = 0;
  for (int i = 7; i >= 0; --i) if ((1 << i) <= len) {
    h = h * 19260817 + XXH3_64bits(key, (1 << i));
    key += (1 << i);
    len -= (1 << i);
  }
  return h;
}


uint64_t MurmurHash64_VL_Update (uint64_t h, const void * _key, int len) {
  const char* key = (const char*)(_key);
  return h * 19260817 + XXH3_64bits(key, len);
}


uint64_t MurmurHash64_VL (const void * _key, int len) {
  const char* key = (const char*)(_key);
  return XXH3_64bits(key, len);
}
uint64_t MurmurHash64_VL_Old (const void * _key, int len) {
  const char* key = (const char*)(_key);
  uint64_t k = 0;
  int i = 0;
  while (i + 8 < len) {
    uint64_t hkey = *(uint64_t*)(key + i);
    k = k * 19260817 + bloom_filters::MurmurHash64(hkey);
    i += 8;  
  }
  {
    uint64_t hkey = *(uint64_t*)(key + i);
    hkey &= ((len & 7) > 0 ? (1ull << (uint64_t(len & 7) * 8)) - 1 : ~0ULL);
    hkey = hkey * 19260817 + len;
    k = k * 19260817 + bloom_filters::MurmurHash64(hkey);
  }
  return k;
}


uint64_t MurmurHash64_VL_Last (const void * _key, int total_len) {
  const char* key = (const char*)(_key);
  uint64_t hkey = *(uint64_t*)(key + (total_len / 8 * 8));
  hkey &= ((total_len & 7) > 0 ? (1ull << (uint64_t(total_len & 7) * 8)) - 1 : ~0ULL);
  hkey = hkey * 19260817 + total_len;
  return bloom_filters::MurmurHash64(hkey);
}

std::vector<std::string> gen_rand8(uint64_t N) {
  std::mt19937_64 rgen(0x20250923);
  std::vector<std::string> ret;
  for (uint64_t i = 0; i < N; i++) {
    uint64_t x = rgen();
    ret.emplace_back((char*)&x, sizeof(uint64_t));
  }
  return ret;
}

std::vector<uint64_t> gen_rand8_int(uint64_t N) {
  std::mt19937_64 rgen(0x20250923);
  std::vector<uint64_t> ret(N);
  for (uint64_t i = 0; i < N; i++) {
    uint64_t x = rgen();
    // uint64_t mask = 0;
    // for (uint64_t j = 0; j < 8; j++) mask|= 63ull<< j * 8;
    // x&=mask;
    ret[i] = x;
  }
  return ret;
}

void test_htable(uint64_t N) {
  auto data = gen_rand8_int(N);
  flat_hash_map<uint64_t, std::pair<uint64_t*, uint64_t>> st;
  {
    int line = 0;
    for (auto s : data) {
      st.emplace(s, std::pair<uint64_t*, uint64_t>(nullptr, line));
      line += 1;
    }  
  }
  

  {
    StopWatch sw;
    PAPIMonitor _;
    uint64_t line = 0, failed_cnt = 0;
    std::mt19937_64 rgen(0x20250923);
    for (uint64_t i = 0; i < N; i++) {
      failed_cnt += st[rgen()].second != line;
      line += 1;
    }
    std::cout << "HT Table: " << failed_cnt << ", cost time = " << sw.GetTimeInSeconds() << ", cycle/op = " << sw.GetTimeInCycles() / data.size() << std::endl;
  }

  
  {
    StopWatch sw;
    PAPIMonitor _;
    uint64_t line = 0, failed_cnt = 0;
    for (auto s : data) {
      failed_cnt += st[s].second != line;
      line += 1;
    }
    std::cout << "HT Table: " << failed_cnt << ", cost time = " << sw.GetTimeInSeconds() << ", cycle/op = " << sw.GetTimeInCycles() / data.size() << std::endl;
  }
}

void test_bf(uint64_t N) {
  auto data = gen_rand8(N);
  InplaceImpalaBlockedBF64BitAVX512 bf(N, 16);
  for (auto& s : data) {
    bf.InsertOnce(*(uint64_t*)s.data());
  }
  {
    StopWatch sw;
    int failed_cnt = 0;
    for (auto& s : data) {
      failed_cnt += bf.LookupOnce(*(uint64_t*)s.data());
    }
    std::cout << failed_cnt << ", cost time = " << sw.GetTimeInSeconds() << ", cycle/op = " << sw.GetTimeInCycles() / data.size() << std::endl;
  }

}

struct CL {
  uint64_t keys[16];
}; 

void test_logN_bf(uint64_t N) {
  auto data = gen_rand8(N);
  std::vector<InplaceImpalaBlockedBF64BitAVX512> bfs;
  flat_hash_map<uint64_t, CL> st;
  for (uint64_t i = 0; i < 4; i++) {
    bfs.emplace_back(N, 16);
  }

  // auto GetLCP = [&](uint64_t X) {

  // };
  
  std::mt19937_64 rgen(0x20250924);
  for (auto& s : data) {
    uint64_t key = *(uint64_t*)s.data();
    for (uint64_t i = 0; i < 4; i++) {
      bfs[i].InsertOnce(key & ((1ull << (4 * (1 << i))) - 1));
    }
    st[key >> 4].keys[key & 15] = key;
  }

  {
    StopWatch sw;
    int failed_cnt = 0;
    for (auto& s : data) {
      uint64_t key = *(uint64_t*)s.data();
      for (uint64_t i = 0; i < 4; i++) {
        failed_cnt += bfs[i].LookupOnce(key);
      }
      failed_cnt += st[key >> 4].keys[key & 15] == key;
    }
    std::cout << failed_cnt << ", cost time = " << sw.GetTimeInSeconds() << ", cycle/op = " << sw.GetTimeInCycles() / data.size() << std::endl;
  }

}

void test_insert_only_bf(uint64_t N) {
  auto data = gen_rand8(N);
  std::vector<InplaceImpalaBlockedBF64BitAVX512> bf;
  // flat_hash_map<uint64_t, CL> st;
  // for (uint64_t i = 0; i < 4; i++) {
  //   bfs.emplace_back(N, 16);
  // }

}

void test_small_bf(uint64_t N) {
  auto data = gen_rand8(N);
  InplaceBlockedBF4BitAVX512 bf(N, 8);
  
  {
    
    for (auto& s : data) {
      bf.InsertOnceHashed(MurmurHash64_VL(s.data(), 8));
    }
  }
  {
    StopWatch sw;
    int succ_cnt = 0;
    for (auto& s : data) {
      succ_cnt += bf.LookupOnceHashed(MurmurHash64_VL(s.data(), 8));
    }
    std::cout << succ_cnt << ", cost time = " << sw.GetTimeInSeconds() << ", cycle/op = " << sw.GetTimeInCycles() / data.size() << std::endl;
  }

  {
    StopWatch sw;
    int succ_cnt = 0;
    std::mt19937_64 rgen(123);
    
    for (uint64_t i = 0; i < N; i++) {
      uint64_t key = rgen();
      succ_cnt += bf.LookupOnceHashed(MurmurHash64_VL((char*) (&key), 8));
    }
    std::cout << succ_cnt << ", cost time = " << sw.GetTimeInSeconds() << ", cycle/op = " << sw.GetTimeInCycles() / data.size() << std::endl;
  }

}


void test_cuckoo(uint64_t N) {
  auto data = gen_rand8(N);
  CuckooFilter64<8> bf(N, 8);
  
  {
    
    for (auto& s : data) {
      bf.InsertOnceHashed(MurmurHash64_VL(s.data(), 8));
    }
  }
  {
    StopWatch sw;
    int succ_cnt = 0;
    for (auto& s : data) {
      succ_cnt += bf.LookupOnceHashed(MurmurHash64_VL(s.data(), 8));
    }
    std::cout << succ_cnt << ", cost time = " << sw.GetTimeInSeconds() << ", cycle/op = " << sw.GetTimeInCycles() / data.size() << std::endl;
  }

  {
    StopWatch sw;
    int succ_cnt = 0;
    std::mt19937_64 rgen(123);
    for (uint64_t i = 0; i < N; i++) {
      uint64_t key = rgen();
      succ_cnt += bf.LookupOnceHashed(MurmurHash64_VL((char*) (&key), 8));
    }
    std::cout << succ_cnt << ", cost time = " << sw.GetTimeInSeconds() << ", cycle/op = " << sw.GetTimeInCycles() / data.size() << std::endl;
  }

}

struct CL8 {
  uint64_t keys[8];
}; 
struct VEC{
  std::vector<uint64_t> keys;
};
inline uint64_t GetMask(int L, int len) {
  return (((1ull << (len)) - 1) << L);
}
void test_insert_only_small_bf(uint64_t N) {
  auto data = gen_rand8_int(N);
  std::sort(data.begin(), data.end());
  
  std::vector<InplaceBlockedBF4BitAVX512> bfs;
  flat_hash_map<uint64_t, VEC> st;
  for (uint64_t i = 0; i < 4; i++) {
    bfs.emplace_back(N << i, 4);
  }

  for (uint64_t t = 0; t < data.size(); t++) {
    uint64_t key = data[t];
    uint64_t key0 = t ? data[t - 1] : 0;
    uint64_t key1 = t + 1 < data.size() ? data[t + 1] : 0;

    uint64_t lcp = 0;
    uint64_t pos = 0;
    for (uint64_t i = 0; i < 8; i++) {
      if (((key ^ key0) & GetMask(64 - (i + 1) * 8, (i + 1) * 8)) == 0 ||
    ((key ^ key1) & GetMask(64 - (i + 1) * 8, (i + 1) * 8)) == 0) {
        pos = i + 1;
        lcp = key & GetMask(64 - (i + 1) * 8, (i + 1) * 8);
      }
    }

    for (uint64_t i = 0; i < 3; i++) {
      int L = (1 << (5 - i));
      for (uint64_t j = 0; j < (1 << i) && (j * 2 + 1) * L <= pos * 8; j++) {
        // std::cout << 64 - (j * 2 + 1) * L << ", " << L << ", " << (key & GetMask(64 - (j * 2 + 1) * L, L)) << std::endl;
        bfs[i].InsertOnce(key & GetMask(64 - (j * 2 + 1) * L, (j * 2 + 1) * L));
      }
    }
      // std::cout << t << ": " << pos << std::endl;
    st[lcp].keys.emplace_back(key);
    // [key >> (64 - pos * 4 - 4) & 15] = key;
  }

  {
    StopWatch sw;
    int succ_cnt = 0;
    for (uint64_t i = 0; i < data.size(); i += 16) {
      int poses[16];
      uint64_t keys[16];
#pragma clang loop unroll(enable) vectorize(enable) interleave(enable)
      for (int k = 0; k < 16; k++) {
        keys[k] = data[i + k];
        poses[k] = 0;
      }
#pragma clang loop unroll(enable)
      for (uint64_t j = 0; j < 3; j++) {
        int L = 1 << (5 - j);
#pragma clang loop unroll(enable) vectorize(enable) interleave(enable)
        for (int k = 0; k < 16; k++) {
      // std::cout << j << ", " << L <<  ", " << pos << ", " << 64 - pos - L << ", " << pos + L << (key & GetMask(64 - pos - L, pos + L)) << std::endl;
          poses[k] = bfs[j].LookupOnce(keys[k] & GetMask(64 - poses[k] - L, poses[k] + L)) ? poses[k] + L : poses[k];
        }
      }
      // int pos = 0;
      // auto a1 = bfs[0].LookupOnce(key & GetMask(64 - 32, 32)) ? 32 : 0;
      // auto a2 = bfs[1].LookupOnce(key & GetMask(64 - 16, 16)) ? 16 : 0;
      // auto a3 = bfs[1].LookupOnce(key & GetMask(64 - 48, 48)) ? 48 : 0;
      // pos = a3 ? a3 : (a1 ? a1 : a2);
      // auto a4 = bfs[2].LookupOnce(key & GetMask(64 - pos - 8, pos + 8)) ? pos + 8 : 0;
      // auto a5 = bfs[3].LookupOnce(key & GetMask(64 - pos - 4, pos + 4)) ? pos + 4 : 0;
      // auto a6 = bfs[3].LookupOnce(key & GetMask(64 - pos - 12, pos + 12)) ? pos + 12 : 0;
      // pos = a6 ? a6 : (a4 ? a4 : a5);
      // std::cout << i << ": " << pos << std::endl;
      // auto iter = st.find(key & GetMask(64 - pos, pos));
      // if (iter != st.end()) {
      //   for (auto ckey : iter->second.keys) {
      //     succ_cnt += key == ckey;
      //   }
      // }

      for (int k = 0; k < 16; k++) {
        int pos = poses[k];
        auto iter = st.find(keys[k] & GetMask(64 - pos, pos));
        bool flag = false;
        if (iter != st.end()) {
          for (auto ckey : iter->second.keys) {
            flag |= keys[k] == ckey;
          }
        } else {
          for (int l = 0; l < 8; l++) {
            auto iter = st.find(keys[k] & GetMask(64 - l * 8, l * 8));
            if (iter != st.end()) {
              for (auto ckey : iter->second.keys) {
                flag |= keys[k] == ckey;
              }
            }
          }
        }
        succ_cnt += flag;
      }
      
    }
    std::cout << succ_cnt << ", cost time = " << sw.GetTimeInSeconds() << ", cycle/op = " << sw.GetTimeInCycles() / data.size() << std::endl;
  }


}

void test_art(const std::vector<uint64_t>& data) {
  uint64_t N = data.size();
  art_tree t;
  art_tree_init(&t);
  {
    StopWatch sw;
    PAPIMonitor _;
    uint64_t line = 1;
    for (uint64_t i = 0; i < N; i++) {
      art_insert(&t, (unsigned char*)(&data[i]), 8, (void*)line);
      line++;
    }  
    std::cout << "Art Build: cost time = " << sw.GetTimeInSeconds() << ", cycle/op = " << sw.GetTimeInCycles() / N << std::endl;
  }
  
  {
    StopWatch sw;
    PAPIMonitor _;
    uint64_t line = 1, succ_cnt = 0;
    uint64_t round_cnt = N / 16 * 16;
    for (uint64_t i = 0; i < round_cnt; i++) {
      uintptr_t val = (uintptr_t)art_search(&t, (unsigned char*)(&data[i]), 8);
      succ_cnt += line == val;
      line++;
    } 
    std::cout << "Art: " << succ_cnt << ", cost time = " << sw.GetTimeInSeconds() << ", cycle/op = " << sw.GetTimeInCycles() / round_cnt << std::endl;
  }
  
}


void test_hot(const std::vector<uint64_t>& data) {
  uint64_t N = data.size();
  HotTrie8B t;
  {
    PAPIMonitor _;
    StopWatch sw;
    for (uint64_t i = 0; i < N; i++) {
      t.Insert(data[i]);
    }  
    std::cout << "Hot Build: cost time = " << sw.GetTimeInSeconds() << ", cycle/op = " << sw.GetTimeInCycles() / N << std::endl;
  }
  
  {
    StopWatch sw;
    PAPIMonitor _;
    uint64_t succ_cnt = 0;
    uint64_t round_cnt = N / 16 * 16;
    for (uint64_t i = 0; i < round_cnt; i++) {
      succ_cnt += t.Lookup(data[i]);
    } 
    std::cout << "Hot: " << succ_cnt << ", cost time = " << sw.GetTimeInSeconds() << ", cycle/op = " << sw.GetTimeInCycles() / round_cnt << std::endl;
  }
  
}


void test_hot_string(const std::vector<std::string>& data) {
  uint64_t N = data.size();
  HotTrieString t;
  {
    PAPIMonitor _;
    StopWatch sw;
    for (uint64_t i = 0; i < N; i++) {
      t.Insert(data[i].c_str());
    }  
    std::cout << "Hot Build: cost time = " << sw.GetTimeInSeconds() << ", cycle/op = " << sw.GetTimeInCycles() / N << std::endl;
  }
  
  
  for (int T = 0; T < 3; T++) {
    StopWatch sw;
    PAPIMonitor _;
    uint64_t succ_cnt = 0;
    uint64_t round_cnt = N / 16 * 16;
    for (uint64_t i = 0; i < round_cnt; i++) {
      succ_cnt += t.Lookup(data[i].c_str());
    } 
    std::cout << "Hot: " << succ_cnt << ", cost time = " << sw.GetTimeInSeconds() << ", cycle/op = " << sw.GetTimeInCycles() / round_cnt << std::endl;
  }
  
}



void test_art_string(const std::vector<std::string>& data) {
  uint64_t N = data.size();
  art_tree t;
  art_tree_init(&t);
  {
    PAPIMonitor _;
    uint64_t line = 1;
    for (uint64_t i = 0; i < N; i++) {
      art_insert(&t, (unsigned char*)(data[i].data()), data[i].size(), (void*)line);
      line++;
    }  
  }
  
  {
    StopWatch sw;
    PAPIMonitor _;
    uint64_t line = 1, succ_cnt = 0;
    uint64_t round_cnt = N / 16 * 16;
    for (uint64_t i = 0; i < round_cnt; i++) {
      uintptr_t val = (uintptr_t)art_search(&t, (unsigned char*)(data[i].data()), data[i].size());
      succ_cnt += line == val;
      line++;
    } 
    std::cout << "Art: " << succ_cnt << ", cost time = " << sw.GetTimeInSeconds() << ", cycle/op = " << sw.GetTimeInCycles() / round_cnt << std::endl;
  }
  
}

template<typename FuncType> 
void dfs_art(art_node* n, char* tmp_str, int& p, FuncType&& func) {
    if (!n) return;
    if (IS_LEAF(n)) {
      func(n);
      return;
    }

    unsigned char* prefix = n->partial;
    for (uint32_t i = 0;i < std::min<uint32_t>(n->partial_len, MAX_PREFIX_LEN); i++) {
      tmp_str[p] = prefix[i];
      p += 1;
    }

    if (n->partial_len > MAX_PREFIX_LEN) {
      art_leaf *l = minimum(n);
      for (uint32_t i = 0;i < n->partial_len - MAX_PREFIX_LEN; i++) {
        tmp_str[p] = l->key[p];
        p += 1;
      }
    }

    func(n);
    

    switch (n->type) {
        case NODE4:
          for (uint64_t i = 0; i < n->num_children; i++) {
            tmp_str[p++] = ((art_node4*)n)->keys[i];
            dfs_art(((art_node4*)n)->children[i], tmp_str, p, func);
            tmp_str[--p] = 0;
          }
          break;
        case NODE16:
          for (uint64_t i = 0; i < n->num_children; i++) {
            tmp_str[p++] = ((art_node16*)n)->keys[i];
            dfs_art(((art_node16*)n)->children[i], tmp_str, p, func);
            tmp_str[--p] = 0;
          }
          break;
        case NODE48:
          for (uint64_t i = 0; i < 256; i++) if (((art_node48*)n)->keys[i]) {
            tmp_str[p++] = i;
            dfs_art(((art_node48*)n)->children[((art_node48*)n)->keys[i] - 1], tmp_str, p, func);
            tmp_str[--p] = 0;
          }
          break;
        case NODE256:
          for (uint64_t i = 0; i < 256; i++) if (((art_node256*)n)->children[i]) {
            tmp_str[p++] = i;
            dfs_art(((art_node256*)n)->children[i], tmp_str, p, func);
            tmp_str[--p] = 0;
          }
          break;
        default:
            abort();
    }

    for (uint32_t i = 0;i < n->partial_len; i++) {
      p -= 1;
      tmp_str[p] = 0;
    }
}

struct HTData {
  art_node* n;
  uint64_t value;
  HTData(art_node *n2, uint64_t value2) :
    n(n2), value(value2) {}
  HTData(art_node *n2) :
    n(n2), value(0) {}

  HTData() : n(nullptr), value(0) {}
};


struct HTData2 {
  art_node* n;
  HTData2(art_node *n2) :
    n(n2) {}

  HTData2() : n(nullptr) {}
};

template<typename BFType, typename HTType, typename NodeType>
struct BFAcc {
  using node_type = NodeType;
  std::vector<BFType> bfs;
  std::vector<HTType> ht;
  std::vector<std::pair<int, int>> nxt;
  int root;

  void GenNextInternal(int L, int R, int &result) {
    if (L == R) {
      result = L;
      return;
    }
    else if(L > R) {
      return;
    }
    uint64_t sum = 0;
    for (int i = L; i <= R; i++) {
      sum += ht[i].size();
    }
    uint64_t mid = R, lsum = 0;
    for (int i = L; i <= R; i++) {
      if (lsum + ht[i].size() >= sum / 2) {
        mid = i;
        break;
      }
      lsum += ht[i].size();
    }
    result = mid;
    // std::cout << L << ", " << R << " -->" << result << std::endl;
    GenNextInternal(L, mid - 1, nxt[result].first);
    GenNextInternal(mid + 1, R, nxt[result].second);
  }
  void GenNext() {
    nxt.resize(bfs.size());

    GenNextInternal(0, bfs.size() - 1, root);
    std::cout << "Root: " << root << std::endl;
  }

  std::pair<NodeType, int> Lookup8(uint64_t key) {
    int pos = 0;
    uint64_t hashed_key = 0;
    
    // alignas(64) uint64_t hashed_keys[8];
    // #pragma clang loop vectorize(enable) unroll(enable)
    // for (uint64_t i = 0; i <= 7; i++) {
    //   hashed_keys[i] = MurmurHash64_8B(key, i);
    // }
    // for (uint64_t i = 0; i <= 7; i++) {
    //   bfs[i].Prefetch(hashed_keys[i]);
    // }
    // pos += bfs[4].LookupOnceHashed(hashed_keys[4]) ? 4 : 0;
    // pos += bfs[pos + 2].LookupOnceHashed(hashed_keys[pos + 2]) ? 2 : 0;
    // pos += bfs[pos + 1].LookupOnceHashed(hashed_keys[pos + 1]) ? 1 : 0;
    // __m512i keys = _mm512_set1_epi64()

    // pos += bfs[8].LookupOnceHashed(MurmurHash64_8B(key, 8)) ? 8 : 0;

    // pos += bfs[4].LookupOnceHashed(MurmurHash64_8B(key, 4)) ? 4 : 0;
    // pos += bfs[pos + 2].LookupOnceHashed(MurmurHash64_8B(key, pos + 2)) ? 2 : 0;
    // pos += bfs[pos + 1].LookupOnceHashed(MurmurHash64_8B(key, pos + 1)) ? 1 : 0;


    
    pos = root;
    int ans = 0;
    // std::cout << "---------" << std::endl;
    while (pos) {
      uint64_t hashed_key2 = MurmurHash64_8B(key, pos);
      bool flag = bfs[pos].LookupOnceHashed(hashed_key2);
      // std::cout << pos << " " << ans << " " << nxt[pos].second << " " << nxt[pos].first << std::endl;
      ans = flag ? pos : ans;
      pos = flag ? nxt[pos].second : nxt[pos].first;
      hashed_key = flag ? hashed_key2 : hashed_key;
    }
    pos = ans;
    
    // uint64_t mask = 0;
    // alignas(64) uint64_t hashed_keys[8];
    // #pragma clang loop vectorize(enable) unroll(enable)
    // for (uint64_t i = 0; i <= 7; i++) {
    //   hashed_keys[i] = MurmurHash64_8B(key, i + 1);
    // }
    // #pragma clang loop vectorize(enable) unroll(enable)
    // for (int i = 0; i <= 7; i++) {
    //   mask |= bfs[i + 1].LookupOnceHashed(hashed_keys[i]) << i;
    // }
    // pos = _tzcnt_u32(~mask);

    // auto a0 = bfs[2].LookupOnceHashed(MurmurHash64_8B(key, 2)) ? 2 : 0;
    // auto a1 = bfs[4].LookupOnceHashed(MurmurHash64_8B(key, 4)) ? 4 : 0;
    // auto a2 = bfs[6].LookupOnceHashed(MurmurHash64_8B(key, 6)) ? 6 : 0;
    // pos = a2 ? a2 : (a1 ? a1 : a0);
    // pos += bfs[pos + 1].LookupOnceHashed(MurmurHash64_8B(key, pos + 1)) ? 1 : 0;

    // int mask = 0;
    // alignas(64) uint32_t *block_id0[8], *block_id1[8];
    // alignas(64) uint32_t mask0[8], mask1[8];
    // #pragma clang loop vectorize(enable) unroll(enable)
    // for (uint64_t i = 0; i <= 7; i++) {
    //   bfs[i].GetLookupHashedAddress(MurmurHash64_8B(key, i), block_id0[i], block_id1[i], mask0[i], mask1[i]);
    // }

    // __m256i mask0_vec = _mm256_load_epi32(mask0);
    // __m256i mask1_vec = _mm256_load_epi32(mask1);
    // __m256i block0 = _mm512_i64gather_epi32(_mm512_load_epi64(block_id0), 0, 1);
    // __m256i block1 = _mm512_i64gather_epi32(_mm512_load_epi64(block_id1), 0, 1);
    // __mmask8 result = _mm256_cmpeq_epi32_mask(mask0_vec & block0, mask0_vec) & _mm256_cmpeq_epi32_mask(mask1_vec & block1, mask1_vec);
    // mask = result >> 1;
    // pos = _tzcnt_u32(~mask);
    
    // uint64_t mask = 0;
    // alignas(64) uint64_t hashed_keys[8];
    // #pragma clang loop vectorize(enable) unroll(enable)
    // for (uint64_t i = 0; i <= 7; i++) {
    //   hashed_keys[i] = MurmurHash64_8B(key, i + 1);
    // }
    // #pragma clang loop vectorize(enable) unroll(enable)
    // for (int i = 0; i <= 7; i++) {
    //   mask |= bfs[i + 1].LookupOnceHashed(hashed_keys[i]) << i;
    // }
    // pos = _tzcnt_u32(~mask);

      // mask |= bfs[1].LookupOnceHashed(MurmurHash64_8B(key, 1)) << 0;
    // mask |= bfs[2].LookupOnceHashed(MurmurHash64_8B(key, 2)) << 1;
    // mask |= bfs[3].LookupOnceHashed(MurmurHash64_8B(key, 3)) << 2;
    // mask |= bfs[4].LookupOnceHashed(MurmurHash64_8B(key, 4)) << 3;
    // mask |= bfs[5].LookupOnceHashed(MurmurHash64_8B(key, 5)) << 4;
    // mask |= bfs[6].LookupOnceHashed(MurmurHash64_8B(key, 6)) << 5;
    // mask |= bfs[7].LookupOnceHashed(MurmurHash64_8B(key, 7)) << 6;

    // std::cout << ((~mask) & 127) << " " << pos << " " << bfs[1].LookupOnceHashed(MurmurHash64_8B(key, 1)) << std::endl;
    auto hash = hashed_key;
    auto ht_iter = ht[pos].find(hash);
    return ht_iter == ht[pos].end() ? std::make_pair(NodeType(), 0) : std::make_pair(ht_iter->second, pos);
  }

  // void inline Lookup8_Batch16_SIMD(uint64_t* keys, std::pair<NodeType, int>* results) {

  // }
  
  void inline Lookup8_Batch16(uint64_t* _keys, std::pair<NodeType, int>* results) {
    constexpr uint64_t BATCH_SIZE = kCommonBatchSize;
    alignas(64) int pos[BATCH_SIZE] = {0};
    alignas(64) uint64_t hashed_keys[BATCH_SIZE] = {0};
    uint64_t* keys = (uint64_t*)__builtin_assume_aligned(_keys, 64);
// #pragma clang loop unroll(enable)
    for (int i = 2; i >= 0; i--) {
      int L = 1 << i;
      alignas(64) uint64_t hashed_keys2[BATCH_SIZE];
      bool flags[BATCH_SIZE];
      for (uint64_t _j = 0; _j < BATCH_SIZE; _j += 16) {
#pragma clang loop vectorize(enable) unroll(enable) interleave(enable)
        for (int k = 0; k < 16; k++) {
          int j = _j + k;
          hashed_keys2[j] = MurmurHash64_8B(keys[j], pos[j] + L);
        }
        
#pragma clang loop vectorize(enable) unroll(enable) interleave(enable)
        for (int k = 0; k < 16; k++) {
          int j = _j + k;
          flags[k] = bfs[pos[j] + L].LookupOnceHashed(hashed_keys2[j]);
        }
        for (int k = 0; k < 16; k++) {
          int j = _j + k;
          bool flag = flags[k];
          pos[j] += flag ? L : 0;
          hashed_keys[j] = flag ? hashed_keys2[j] : hashed_keys[j];
        }
      }
    }

    for (uint64_t j = 0; j < BATCH_SIZE; j++) {
      auto hash = hashed_keys[j];
      auto ht_iter = ht[pos[j]].find(hash);
      if (j + 16 < BATCH_SIZE) {
        ht[pos[j + 16]].prefetch(hashed_keys[j + 16]);
      }
      results[j] = ht_iter == ht[pos[j]].end() ? std::make_pair(NodeType(), 0) : std::make_pair(ht_iter->second, pos[j]);
    }
  }

  
//   void inline Lookup8_Batch64(char* keys[64], std::pair<NodeType, int>* results) {
//     alignas(64) int pos[64] = {0};
//     {
//       alignas(64) uint64_t hashed_keys[64];
// #pragma clang loop vectorize(enable) unroll(enable) interleave(enable)
//       for (uint64_t j = 0; j < 64; j++) {
//         hashed_keys[j] = MurmurHash64_8B(keys[j], 4);
//         // __builtin_prefetch(bfs[4].GetLookupAddress(hashed_keys[j]));
//       }

// #pragma clang loop vectorize(enable) unroll(enable) interleave(enable)
//       for (uint64_t j = 0; j < 64; j++) {
//         pos[j] += bfs[4].LookupOnceHashed(hashed_keys[j]) ? 4 : 0;
//       }
//     }
// #pragma clang loop vectorize(enable) unroll(enable) interleave(enable)
//     for (int i = 1; i >= 0; i--) {
//       int L = 1 << i;
//       alignas(64) uint64_t hashed_keys[64];
// #pragma clang loop vectorize(enable) unroll(enable) interleave(enable)
//       for (uint64_t j = 0; j < 64; j++) {
//         hashed_keys[j] = MurmurHash64_8B(keys[j], pos[j] + L);
//         // __builtin_prefetch(bfs[pos[j] + L].GetLookupAddress(hashed_keys[j]));
//       }

// #pragma clang loop vectorize(enable) unroll(enable) interleave(enable)
//       for (uint64_t j = 0; j < 64; j++) {
//         pos[j] += bfs[pos[j] + L].LookupOnceHashed(hashed_keys[j]) ? L : 0BATCH_SIZE;
//       }
//   //     auto result = bfs[L].Lookup16HashedKeys(hashed_keys);
//   // #pragma clang loop vectorize(enable) unroll(enable) interleave(enable)
//   //     for (uint64_t j = 0; j < 16; j++) {
//   //       pos[j] += (result >> j & 1) ? L : 0;
//   //     }
//     }

//     for (uint64_t j = 0; j < 64; j++) {
//       auto hash = MurmurHash64_8B(keys[j], pos[j]);
//       auto ht_iter = ht.find(hash);
//       results[j] = ht_iter == ht.end() ? std::make_pair(NodeType(), 0) : std::make_pair(ht_iter->second, pos[j]);
//     }
//   }

  XXH3_state_t* states[16] = {0};
  XXH3_state_t* tmp_states[16] = {0};

  BFAcc() {
    for (uint64_t i = 0; i < 16; i++) {
      states[i] = XXH3_createState();
      tmp_states[i] = XXH3_createState();
    }  
  }
  
  // slow function.
  void inline Lookup256_Batch16_XXH3States(char* keys[16], int lengths[16], std::pair<NodeType, int>* results) {
    alignas(64) int pos[16] = {0};
    alignas(64) uint64_t hashed_keys[16] = {0};
    for (uint64_t i = 0; i < 16; i++) {
      XXH3_64bits_reset(states[i]);
      XXH3_64bits_reset(tmp_states[i]);
    }
    
// #pragma clang loop unroll(enable)
    for (int i = 7; i >= 0; i--) {
      int L = 1 << i;
      alignas(64) uint64_t hashed_keys2[16] = {0};
#pragma clang loop vectorize(enable) unroll(enable) interleave(enable)
      for (uint64_t j = 0; j < 16; j++) if (pos[j] + L <= lengths[j]) {
        XXH3_copyState(tmp_states[j], states[j]);
        XXH3_64bits_update(states[j], keys[j] + pos[j], L);
        hashed_keys2[j] = XXH3_64bits_digest(states[j]);
        bfs[pos[j] + L].Prefetch(hashed_keys2[j]);
      }

#pragma clang loop vectorize(enable) unroll(enable) interleave(enable)
      for (uint64_t j = 0; j < 16; j++) if (pos[j] + L <= lengths[j]) {
        bool flag = bfs[pos[j] + L].LookupOnceHashed(hashed_keys2[j]);
        pos[j] += flag ? L : 0;
        hashed_keys[j] = flag ? hashed_keys2[j] :hashed_keys[j];
      }
    }

    for (uint64_t j = 0; j < 16; j++) {
      auto hash = hashed_keys[j];
      auto ht_iter = ht[pos[j]].find(hash);
      results[j] = ht_iter == ht[pos[j]].end() ? std::make_pair(NodeType(), 0) : std::make_pair(ht_iter->second, pos[j]);
    }
  }

  void inline Lookup256_Batch16(char** keys, int* lengths, std::pair<NodeType, int>* results) {
    constexpr uint64_t BATCH_SIZE = kCommonBatchSize;
    alignas(64) int pos[BATCH_SIZE] = {0};
    alignas(64) uint64_t hashed_keys[BATCH_SIZE] = {0};

    for (int i = 7; i >= 0; i--) {
      int L = 1 << i;
      for (uint64_t _j = 0; _j < BATCH_SIZE; _j += 16) {
      alignas(64) uint64_t hashed_keys2[16] = {0};
#pragma clang loop vectorize(enable) unroll(enable) interleave(enable)
        for (int k = 0; k < 16; k++) {
          int j = _j + k;
          if (pos[j] + L <= lengths[j]) {
            hashed_keys2[k] = MurmurHash64_VL(keys[j], L + pos[j]);
            // hashed_keys2[j] = MurmurHash64_VL_Update(hashed_keys[j], keys[j] + pos[j], L);
            bfs[pos[j] + L].Prefetch(hashed_keys2[k]);
          }
        }
#pragma clang loop vectorize(enable) unroll(enable) interleave(enable)
        for (int k = 0; k < 16; k++) {
          int j = _j + k;
          if (pos[j] + L <= lengths[j]) {
            bool flag = bfs[pos[j] + L].LookupOnceHashed(hashed_keys2[k]);
            pos[j] += flag ? L : 0;
            hashed_keys[j] = flag ? hashed_keys2[k] : hashed_keys[j];
          }
        }
      }
    }

   
    for (uint64_t j = 0; j < BATCH_SIZE; j++) {
      auto hash = hashed_keys[j];
      if (j + 16 < BATCH_SIZE) {
        ht[pos[j + 16]].prefetch(hashed_keys[j + 16]);
      }
      auto ht_iter = ht[pos[j]].find(hash);
      results[j] = ht_iter == ht[pos[j]].end() ? std::make_pair(NodeType(), 0) : std::make_pair(ht_iter->second, pos[j]);
    }
  }

  
  std::pair<NodeType, int> inline Lookup256(char* key, int length) {
    int pos = 0;
    // int lookup_cnt = 0;
    uint64_t hashed_key = 0;
    // uint64_t bg_cycle = __rdtsc();
// #pragma clang loop unroll(enable)
//     for (int i = 7; i >= 0; i--) if (pos + (1 << i) <= length) {
//       int L = 1 << i;
//       uint64_t hashed_key2 = MurmurHash64_VL(key, pos + L);
//       bool flag = bfs[pos + L].LookupOnceHashed(hashed_key2);
//       lookup_cnt  += 1;
//       pos += flag ? L : 0;
//       hashed_key = flag ? hashed_key2 : hashed_key;
//     }
//     int ans2 = pos;
    pos = root;
    int ans = 0;
    // std::cout << "---------" << std::endl;
    while (pos) {
      uint64_t hashed_key2 = MurmurHash64_VL(key, pos);
      bool flag = // ht[pos].count(hashed_key2);
      bfs[pos].LookupOnceHashed(hashed_key2);
      // std::cout << pos << " " << ans << " " << nxt[pos].second << " " << nxt[pos].first << std::endl;
      ans = flag ? pos : ans;
      pos = flag ? nxt[pos].second : nxt[pos].first;
      hashed_key = flag ? hashed_key2 : hashed_key;
    }
    pos = ans;
    // if (ans != ans2) {
    //   std::cout << ans << " " << ans2 << std::endl;
    // }

    // std::cout << length << "/ " << pos << "/" << lookup_cnt << "/" << __rdtsc() - bg_cycle << ", ";

    // int L = 0, R = length;
    // while (L <= R) {
    //   int mid = (L + R) / 2;
    //   uint64_t hashed_key2 = MurmurHash64_VL(key, mid);
    //   bool flag = bfs[mid].LookupOnceHashed(hashed_key2);
    //   if (flag) {
    //     L = mid + 1;
    //     pos = mid;
    //     hashed_key = hashed_key2;
    //   } else {
    //     R = mid - 1;
    //   }
    // }

    auto hash = hashed_key;
    auto ht_iter = ht[pos].find(hash);
    return ht_iter == ht[pos].end() ? std::make_pair(NodeType(), 0) : std::make_pair(ht_iter->second, pos);
  }


};
using DefaultBFAcc = BFAcc<InplaceBlockedBF4BitAVX512, flat_hash_map<uint64_t, HTData2>, HTData2>;
// using DefaultBFAcc = BFAcc<InplaceBlockedBF4BitAVX512, flat_hash_map<uint64_t, HTData>, HTData>;
// using DefaultBFAcc = BFAcc<CuckooFilter64<8>, flat_hash_map<uint64_t, HTData>, HTData>;
// using DefaultBFAcc = BFAcc<CuckooFilter64<12>, flat_hash_map<uint64_t, HTData2>, HTData2>;

DefaultBFAcc build_bf_for_art(art_tree& t) {
  alignas(64) char tmp_str[256] = {0};
  int tmp_str_p = 0;
  uint64_t num_bf_keys[256] = {0};
  int cnt = 0;
  std::vector<std::vector<uint64_t>> insert_bf_keys(256);
  DefaultBFAcc ret;
  ret.ht.resize(256);
  dfs_art(t.root, tmp_str, tmp_str_p, [&](art_node* n){
    if (IS_LEAF(n)) {
      return;
    }
    int plen = (IS_LEAF(n) ? 0 : n->partial_len) + (n != t.root);
    cnt += 1;
    for (int i = tmp_str_p; i > tmp_str_p - plen; i--) {
      num_bf_keys[i] += 1;
      insert_bf_keys[i].push_back(MurmurHash64_8B(*(uint64_t*)tmp_str, i));
    }
    // ret.ht.emplace(MurmurHash64_8B(tmp_str, tmp_str_p), HTData(n, IS_LEAF(n) ? (uint64_t) LEAF_RAW(n)->value : 0));
    ret.ht[tmp_str_p].emplace(MurmurHash64_8B(*(uint64_t*)tmp_str, tmp_str_p), DefaultBFAcc::node_type(n));
  });
  for (uint64_t i = 0; i < 16; i++) {
    int bpk = std::max<uint64_t>(16, 512 / std::max<uint64_t>(1, num_bf_keys[i]));
    ret.bfs.emplace_back(std::max<uint64_t>(1, num_bf_keys[i]), bpk);
    if (num_bf_keys[i]) {
      std::cout << i << ": " << num_bf_keys[i] << " " << ret.bfs[i].GetSize() << "KiB" << std::endl;
    }
    for (uint64_t j = 0; j < insert_bf_keys[i].size(); j++) {
      ret.bfs[i].InsertOnceHashed(insert_bf_keys[i][j]);
    }
  }

  for (uint64_t i = 0; i < ret.ht.size(); i++) if (ret.ht[i].size()) {
    std::cout << "HT Length: " << i << ", HT size:" << ret.ht[i].size() << std::endl;
  }

  ret.GenNext();
  

  return ret;
}

DefaultBFAcc build_bf_for_art_string(art_tree& t) {
  alignas(64) char tmp_str[256] = {0};
  int tmp_str_p = 0;
  uint64_t num_bf_keys[256] = {0};
  int cnt = 0;
  std::vector<std::vector<uint64_t>> insert_bf_keys(256);
  std::vector<std::vector<std::pair<uint64_t, DefaultBFAcc::node_type>>> insert_hash_keys(256);
  DefaultBFAcc ret;
  ret.ht.resize(256);
  dfs_art(t.root, tmp_str, tmp_str_p, [&](art_node* n){
    if (IS_LEAF(n)) {
      return;
    }
    int plen = (IS_LEAF(n) ? 0 : n->partial_len) + (n != t.root);
    cnt += 1;
    for (int i = tmp_str_p; i > tmp_str_p - plen; i--) {
      num_bf_keys[i] += 1;
      insert_bf_keys[i].push_back(MurmurHash64_VL(tmp_str, i));
    }
    // ret.ht.emplace(MurmurHash64_VL(tmp_str, tmp_str_p), HTData(n, IS_LEAF(n) ? (uint64_t) LEAF_RAW(n)->value : 0));
    insert_hash_keys[tmp_str_p].emplace_back(MurmurHash64_VL(tmp_str, tmp_str_p), DefaultBFAcc::node_type(n));
  });
  for (uint64_t i = 0; i < 256; i++) {
    int bpk = std::max<uint64_t>(32, 512 / std::max<uint64_t>(1, num_bf_keys[i]));
    ret.bfs.emplace_back(std::max<uint64_t>(1, num_bf_keys[i]), bpk);
    if (num_bf_keys[i]) {
      std::cout << i << ": " << num_bf_keys[i] << " " << ret.bfs[i].GetSize() << "KiB" << std::endl;
    }
    for (uint64_t j = 0; j < insert_bf_keys[i].size(); j++) {
      ret.bfs[i].InsertOnceHashed(insert_bf_keys[i][j]);
    }
    ret.ht[i].reserve(insert_hash_keys[i].size());
    for (auto h : insert_hash_keys[i]) {
      ret.ht[i].emplace(h.first, h.second);
    }
  }

  for (uint64_t i = 0; i < ret.ht.size(); i++) if (ret.ht[i].size()) {
    std::cout << "HT Length: " << i << ", HT size:" << ret.ht[i].size() << std::endl;
  }

  ret.GenNext();

  return ret;
}


void test_bf_trie(const std::vector<uint64_t>& data) {
  uint64_t N = data.size();
  art_tree t;
  art_tree_init(&t);
  {
    StopWatch sw;
    PAPIMonitor _;
    uint64_t line = 1;
    for (uint64_t i = 0; i < N; i++) {
      art_insert(&t, (unsigned char*)(&data[i]), 8, (void*)line);
      line++;
    }  
    std::cout << "cost time = " << sw.GetTimeInSeconds() << ", cycle/op = " << sw.GetTimeInCycles() / N << std::endl;
  }
  
  DefaultBFAcc acc;
  {

    PAPIMonitor _;
    StopWatch sw;
    acc = build_bf_for_art(t);
    std::cout << "cost time = " << sw.GetTimeInSeconds() << ", cycle/op = " << sw.GetTimeInCycles() / N << std::endl;
  }
  {
    StopWatch sw;
    PAPIMonitor _;
    uint64_t line = 1, succ_cnt = 0, retry_cnt = 0, failed_cnt = 0;
    uint64_t round_cnt = N / 16 * 16;
    for (uint64_t i = 0; i < round_cnt; i++) {
      auto key = data[i];
      auto [result, pos] = acc.Lookup8(key);
      uint64_t val = -1;

      // if (!result.n || !IS_LEAF(result.n) || leaf_matches(LEAF_RAW(result.n), (unsigned char*)key, 8, 0) != 0) {
      //   val = (uint64_t) art_search(&t, (unsigned char*)key, 8);
      //   retry_cnt ++;
      // }
      
      // val = (uint64_t) art_search_from_node(result, (unsigned char*)(key), 8, pos);
      
      // else if (IS_LEAF(result.n)) {
      //   val = (uint64_t) LEAF_RAW(result.n)->value;
      // }

      // else if (IS_LEAF(result)) {
      //   val = (uint64_t) LEAF_RAW(result);
      // }

      // val = (uint64_t)result;
      failed_cnt += !result.n;
      
      val = pos;
      if (result.n) {
        auto p = find_child(result.n, ((char*)(&key))[pos]);
        if (!p || !IS_LEAF(*p)) {
          val = (uint64_t) art_search(&t, (unsigned char*)(&key), 8);
          retry_cnt++;
        }
        
        else if (IS_LEAF(*p) && !leaf_matches(LEAF_RAW(*p), (unsigned char*)(&key), 8, 0)) {
          val = (uint64_t)(LEAF_RAW(*p))->value;
        }
      } else {
        val = (uint64_t) art_search(&t, (unsigned char*)(&key), 8);
        retry_cnt++;
      }
      
      succ_cnt += line == val;
      line++;

    } 
    std::cout << "BF Trie: " << failed_cnt << ", " << retry_cnt << ", " << succ_cnt << ", cost time = " << sw.GetTimeInSeconds() << ", cycle/op = " << sw.GetTimeInCycles() / round_cnt << std::endl;
  }
}




void test_bf_trie_batched(const std::vector<uint64_t>& data) {
  uint64_t N = data.size();
  art_tree t;
  art_tree_init(&t);
  {
    StopWatch sw;
    PAPIMonitor _;
    uint64_t line = 1;
    for (uint64_t i = 0; i < N; i++) {
      art_insert(&t, (unsigned char*)(&data[i]), 8, (void*)line);
      line++;
    }  
    std::cout << "cost time = " << sw.GetTimeInSeconds() << ", cycle/op = " << sw.GetTimeInCycles() / N << std::endl;
  }
  
  DefaultBFAcc acc;
  {

    PAPIMonitor _;
    StopWatch sw;
    acc = build_bf_for_art(t);
    std::cout << "cost time = " << sw.GetTimeInSeconds() << ", cycle/op = " << sw.GetTimeInCycles() / N << std::endl;
  }
  {
    StopWatch sw;
    PAPIMonitor _;
    uint64_t line = 1, succ_cnt = 0, retry_cnt = 0, failed_cnt = 0;
    constexpr auto BATCH_SIZE = kCommonBatchSize;
    uint64_t round_cnt = N / BATCH_SIZE * BATCH_SIZE;
    uint64_t failed_keys[BATCH_SIZE + 1024], corr[BATCH_SIZE + 1024], failed_key_sz = 0;

    uint64_t stat_lookup_bf = 0;
    uint64_t stat_lookup_art_leaf = 0;
    uint64_t stat_lookup_find_child = 0;
    uint64_t stat_lookup_failed = 0;


    for (uint64_t i = 0; i < round_cnt; i += BATCH_SIZE) {
      std::pair<DefaultBFAcc::node_type, int> results[BATCH_SIZE];
      StopWatch _s;
      alignas(64) uint64_t keys[BATCH_SIZE];
      for (uint64_t j = 0; j < BATCH_SIZE; j++) {
        keys[j] = (data[i + j]);
      }

      acc.Lookup8_Batch16(keys, results);
      stat_lookup_bf += _s.GetTimeInCycles(); 
      _s.Reset();

      for (uint64_t j = 0; j < BATCH_SIZE; j++) {
        auto [result, pos] = results[j];
        auto key = keys[j];
        uint64_t val = -1;

        failed_cnt += !result.n;

        // if (!result.n || !IS_LEAF(result.n)) {
        //   // val = (uint64_t) art_search(&t, (unsigned char*)key, 8);
        //   failed_keys[failed_key_sz] = data[i + j];
        //   corr[failed_key_sz] = line;
        //   failed_key_sz++;
        //   retry_cnt++;
        // }

        // else {
        //   val = result.value;
        // }

        val = pos;
        if (result.n) {
          auto p = find_child(result.n, ((char*)(&key))[pos]);
          if (!p || !IS_LEAF(*p)) {
            failed_keys[failed_key_sz] = data[i + j];
            corr[failed_key_sz] = line;
            failed_key_sz++;
            retry_cnt++;
          }
          
          else if (IS_LEAF(*p) && !leaf_matches(LEAF_RAW(*p), (unsigned char*)(&key), 8, 0)) {
            val = (uint64_t)(LEAF_RAW(*p))->value;
          }
          
        } else {
          failed_keys[failed_key_sz] = data[i + j];
          corr[failed_key_sz] = line;
          failed_key_sz++;
          retry_cnt++;
        }
        
        // else if (IS_LEAF(result.n) && !leaf_matches(LEAF_RAW(result.n), (unsigned char*)key, 8, 0)) {
        //   val = (uint64_t) LEAF_RAW(result.n)->value;
        // }
        
        succ_cnt += line == val;
        line++;
      } 
      stat_lookup_art_leaf += _s.GetTimeInCycles();

      if (failed_key_sz >= 1024 || i + BATCH_SIZE >= round_cnt) {
        _s.Reset();
        for (uint32_t j = 0; j < failed_key_sz; j++) {
          auto val = (uint64_t) art_search(&t, (unsigned char*)(&failed_keys[j]), 8);
          succ_cnt += corr[j] == val;
        }
        stat_lookup_failed += _s.GetTimeInCycles();
        failed_key_sz = 0;
      }
    }
          
    std::cout << "Stat BF Trie Batched: " << stat_lookup_bf / round_cnt << ", " << stat_lookup_find_child / round_cnt << ", " << stat_lookup_art_leaf / round_cnt << ", " << stat_lookup_failed / round_cnt << std::endl;
    std::cout << "BF Trie Batched: " << failed_cnt << " , " << retry_cnt << ", " << succ_cnt << ", cost time = " << sw.GetTimeInSeconds() << ", cycle/op = " << sw.GetTimeInCycles() / round_cnt << std::endl;
  }
}

void test_bf_trie_batched_string(const std::vector<std::string>& data) {
  uint64_t N = data.size();
  art_tree t;
  art_tree_init(&t);
  {
    StopWatch sw;
    PAPIMonitor _;
    uint64_t line = 1;
    for (uint64_t i = 0; i < N; i++) {
      art_insert(&t, (unsigned char*)(data[i].data()), data[i].size() + 1, (void*)line);
      line++;
    }  
    std::cout << "cost time = " << sw.GetTimeInSeconds() << ", cycle/op = " << sw.GetTimeInCycles() / N << std::endl;
  }
  
  DefaultBFAcc acc;
  {

    PAPIMonitor _;
    StopWatch sw;
    acc = build_bf_for_art_string(t);
    std::cout << "cost time = " << sw.GetTimeInSeconds() << ", cycle/op = " << sw.GetTimeInCycles() / N << std::endl;
  }
  for (uint64_t T = 0; T < 3; T++) {
    StopWatch sw;
    PAPIMonitor _;
    uint64_t line = 1, succ_cnt = 0, retry_cnt = 0, failed_cnt = 0;
    constexpr auto BATCH_SIZE = kCommonBatchSize;
    uint64_t round_cnt = N / BATCH_SIZE * BATCH_SIZE;
    const std::string* failed_keys[BATCH_SIZE + 1024];
    uint64_t corr[BATCH_SIZE + 1024], failed_key_sz = 0;

    
    uint64_t stat_lookup_bf = 0;
    uint64_t stat_lookup_art_leaf = 0;
    uint64_t stat_lookup_find_child = 0;
    uint64_t stat_lookup_failed = 0;

    for (uint64_t i = 0; i < round_cnt; i += BATCH_SIZE) {
      std::pair<DefaultBFAcc::node_type, int> results[BATCH_SIZE];
      char* keys[BATCH_SIZE];
      int len[BATCH_SIZE];
      StopWatch _s;

      for (uint64_t j = 0; j < BATCH_SIZE; j++) {
        keys[j] = (char*)(data[i + j].data());
        len[j] = data[i + j].size() + 1;
      }

      acc.Lookup256_Batch16(keys, len, results);

      stat_lookup_bf += _s.GetTimeInCycles();
      _s.Reset();

      for (uint64_t j = 0; j < BATCH_SIZE; j++) {
        auto [result, pos] = results[j];
        auto key = keys[j];
        uint64_t val = -1;
        if (j + 16 < BATCH_SIZE && results[j + 16].first.n) {
          _mm_prefetch(results[j + 16].first.n, _MM_HINT_NTA);
        }

        failed_cnt += !result.n;

        // if (result.n && !IS_LEAF(result.n)) {
        //   std::cout << data[i + j] << ", "<<std::string((char*)result.n->partial,result.n->partial_len) << "," << pos << "|";
        // }

        if (result.n) {
          auto p = find_child(result.n, key[pos]);
          if (!p || !IS_LEAF(*p)) {
            failed_keys[failed_key_sz] = &data[i + j];
            corr[failed_key_sz] = line;
            failed_key_sz++;
            retry_cnt++;
          }
          
          else if (IS_LEAF(*p) && !leaf_matches(LEAF_RAW(*p), (unsigned char*)key, len[j], 0)) {
            val = (uint64_t)(LEAF_RAW(*p))->value;
          }
        } else {
          failed_keys[failed_key_sz] = &data[i + j];
          corr[failed_key_sz] = line;
          failed_key_sz++;
            retry_cnt++;
        }

        
        
        succ_cnt += line == val;
        line++;
      } 

      
      stat_lookup_art_leaf += _s.GetTimeInCycles();
      _s.Reset();

      if (failed_key_sz >= 1024 || i + BATCH_SIZE >= round_cnt) {
        _s.Reset();
        for (uint32_t j = 0; j < failed_key_sz; j++) {
          auto val = (uint64_t) art_search(&t, (unsigned char*)(failed_keys[j]->data()), failed_keys[j]->size() + 1);
          succ_cnt += corr[j] == val;
        }
        failed_key_sz = 0;
        stat_lookup_failed += _s.GetTimeInCycles();
      }
    }
    std::cout << "Stat BF Trie Batched String: " << stat_lookup_bf / round_cnt << ", " << stat_lookup_art_leaf / round_cnt << ", " << stat_lookup_find_child / round_cnt << ", " << stat_lookup_failed / round_cnt << std::endl;
    std::cout << "BF Trie Batched String: " << failed_cnt << " , " << retry_cnt << ", " << succ_cnt << ", cost time = " << sw.GetTimeInSeconds() << ", cycle/op = " << sw.GetTimeInCycles() / round_cnt << std::endl;
  }
}

void test_bf_trie_string(const std::vector<std::string>& data) {
  uint64_t N = data.size();
  art_tree t;
  art_tree_init(&t);
  {
    StopWatch sw;
    PAPIMonitor _;
    uint64_t line = 1;
    for (uint64_t i = 0; i < N; i++) {
      art_insert(&t, (unsigned char*)(data[i].data()), data[i].size() + 1, (void*)line);
      line++;
    }  
    std::cout << "cost time = " << sw.GetTimeInSeconds() << ", cycle/op = " << sw.GetTimeInCycles() / N << std::endl;
  }
  
  DefaultBFAcc acc;
  {

    PAPIMonitor _;
    StopWatch sw;
    acc = build_bf_for_art_string(t);
    std::cout << "cost time = " << sw.GetTimeInSeconds() << ", cycle/op = " << sw.GetTimeInCycles() / N << std::endl;
  }
  for (uint64_t T = 0; T < 3; T++) {
    StopWatch sw;
    PAPIMonitor _;
    uint64_t line = 1, succ_cnt = 0, retry_cnt = 0, failed_cnt = 0;
    uint64_t round_cnt = N / 16 * 16;
    for (uint64_t i = 0; i < round_cnt; i++) {

      auto [result, pos] = acc.Lookup256((char*)data[i].data(), data[i].size() + 1);
      auto key = data[i].data();
      auto len = data[i].size() + 1;
      uint64_t val = -1;

      failed_cnt += !result.n;

      // if (result.n && !IS_LEAF(result.n)) {
      //   std::cout << data[i + j] << ", "<<std::string((char*)result.n->partial,result.n->partial_len) << "," << pos << "|";
      // }
      val = pos;
      if (result.n) {
        auto p = find_child(result.n, key[pos]);
        if (!p || !IS_LEAF(*p)) {
          val = (uint64_t) art_search(&t, (unsigned char*)(data[i].data()), (data[i].size() + 1));
          retry_cnt++;
        }
        
        else if (IS_LEAF(*p) && !leaf_matches(LEAF_RAW(*p), (unsigned char*)key, len, 0)) {
          val = (uint64_t)(LEAF_RAW(*p))->value;
        }
      } else {
        val = (uint64_t) art_search(&t, (unsigned char*)(data[i].data()), (data[i].size() + 1));
          retry_cnt++;
      }

      
      
      succ_cnt += line == val;
      line++;
    }
    std::cout << "BF Trie String: " << failed_cnt << " , " << retry_cnt << ", " << succ_cnt << ", cost time = " << sw.GetTimeInSeconds() << ", cycle/op = " << sw.GetTimeInCycles() / round_cnt << std::endl;
  }
}

struct HTData_SA {
  std::pair<uint64_t, const uint64_t*>* ptrs = 0;
  int len = 0, alloc_len = 0;
  void resize(int N) {
    auto new_ptrs = new std::pair<uint64_t, const uint64_t*>[N];
    memcpy(new_ptrs, ptrs, len * sizeof(std::pair<uint64_t, uint64_t*>));
    alloc_len = N;
    delete[] ptrs;
    ptrs = new_ptrs;
  }
  void emplace_back(uint64_t x, const uint64_t* p) {
    if (len >= alloc_len) {
      resize(std::min(256, std::max(4, alloc_len * 2)));
    }
    ptrs[len++] = std::make_pair(x, p);
  }
  uint64_t size() {
    return len;
  }
};

// using SADefaultBFAcc = BFAcc<InplaceBlockedBF4BitAVX512, flat_hash_map<uint64_t, HTData_SA>, HTData_SA>;
using SADefaultBFAcc = BFAcc<CuckooFilter64<12>, flat_hash_map<uint64_t, HTData_SA>, HTData_SA>;

SADefaultBFAcc build_bf_for_sa(const std::vector<uint64_t>& sorted_data) {
  SADefaultBFAcc ret;
  std::vector<std::vector<uint64_t>> insert_bf_keys(256);
  uint64_t N = sorted_data.size();
  ret.ht.resize(256);
  uint64_t lst_lcp = 0;
  for (uint64_t i = 0; i < N; i++) {
    uint64_t lcp = 0;
    if (i > 0) {
      while (lcp < 8) {
        uint64_t mask = (lcp + 1 < 8 ? (1ull << ((lcp + 1) * 8)) - 1 : ~0ull);
        if ((sorted_data[i - 1] & mask) == (sorted_data[i] & mask)) lcp++;
        else break;
      }    
    } else {
      lcp = 7;
    }
    
    for (uint64_t j = 0; j <= lcp; j++) {
      uint64_t h = MurmurHash64_8B(sorted_data[i], j + 1);
      if (i == 0 || (lst_lcp <= lcp && j >= lst_lcp) || (lst_lcp > lcp && j == lcp)) {
        insert_bf_keys[j + 1].emplace_back(h);
      }
      if (i == 0 || (j == lcp)) {
        ret.ht[j + 1][h].emplace_back(sorted_data[i], &sorted_data[i]);
      }
    }

    lst_lcp = lcp;
    
  }
  for (uint64_t i = 0; i < 256; i++) {
    ret.bfs.emplace_back(std::max<int>(1, insert_bf_keys[i].size()), 8);
    if (insert_bf_keys[i].size()) {
      for (auto k : insert_bf_keys[i]) {
        ret.bfs[i].InsertOnceHashed(k);
      }
    }
  }
  return ret;
}

void test_bf_sorted_array(const std::vector<uint64_t>& _data) {
  uint64_t N = _data.size();
  auto A = _data;
  auto data = _data;
  std::sort(data.begin(), data.end());
  for (uint64_t i = 0; i < N; i++) data[i] = __builtin_bswap64(data[i]);

  std::mt19937_64 rgen(0x20251011);
  std::shuffle(A.begin(), A.end(), rgen);
  for (uint64_t i = 0; i < N; i++) A[i] = __builtin_bswap64(A[i]);

  SADefaultBFAcc acc;
  {
    PAPIMonitor _;
    StopWatch sw;
    acc = build_bf_for_sa(data);
    std::cout << "cost time = " << sw.GetTimeInSeconds() << ", cycle/op = " << sw.GetTimeInCycles() / N << std::endl;
  }
  {
    PAPIMonitor _;
    StopWatch sw;
    constexpr uint64_t BATCH_SIZE = kCommonBatchSize;
    uint64_t round_cnt = N / BATCH_SIZE * BATCH_SIZE; 
    uint64_t succ_cnt = 0, retry_cnt = 0, failed_cnt = 0;
    uint64_t failed_keys[BATCH_SIZE + 1024], failed_key_sz = 0;

    
    uint64_t stat_lookup_bf = 0;
    uint64_t stat_lookup_art_leaf = 0;
    uint64_t stat_lookup_find_child = 0;
    uint64_t stat_lookup_failed = 0;
      int mxl = 0;

    for (uint64_t i = 0; i < round_cnt; i += BATCH_SIZE) {
      alignas(64) uint64_t keys[BATCH_SIZE];
      std::pair<SADefaultBFAcc::node_type, int> results[BATCH_SIZE];
      StopWatch _s;
      for (uint64_t j = 0; j < BATCH_SIZE; j++) {
        keys[j] = A[i + j];
      }
      acc.Lookup8_Batch16(keys, results);
      stat_lookup_bf += _s.GetTimeInCycles();
      _s.Reset();
      for (uint64_t j = 0; j < BATCH_SIZE; j++) {
        auto [result, pos] = results[j];
        if (!result.size()) {
          failed_keys[failed_key_sz] = A[i + j];
          failed_key_sz += 1;
          failed_cnt += 1;
        } else {
          // auto p = result.ptrs[0].second;
          // for (uint64_t k = 0; k < result.size(); k++) {
          //   auto q = result.ptrs[k];
          //   if (A[i + j] > q.first) {
          //     break;
          //   } else {
          //     p = q.second;
          //   }
          // }
          auto r = std::lower_bound(result.ptrs, result.ptrs + result.size(), std::make_pair(A[i + j], 0), [&](auto x, auto y) {
            return x.first < y.first;
          });
          auto p = r == result.ptrs + result.size() ? result.ptrs[0].second : r->second;
          succ_cnt += *p == A[i + j];
        }
      }
      stat_lookup_art_leaf += _s.GetTimeInCycles();
      _s.Reset();
      if (failed_key_sz >= 1024 || i + BATCH_SIZE >= round_cnt) {
        _s.Reset();
        for (uint32_t j = 0; j < failed_key_sz; j++) {
          auto val = *std::lower_bound(data.begin(), data.end(), failed_keys[j] ,[&](auto x, auto y) {
            return __builtin_bswap64(x) < __builtin_bswap64(y);
          });
          succ_cnt += failed_keys[j] == val;
        }
        failed_key_sz = 0;
        stat_lookup_failed += _s.GetTimeInCycles();
      }
    } 
    std::cout << "Stat BF Sorted Array: " << stat_lookup_bf / round_cnt << ", " << stat_lookup_art_leaf / round_cnt << ", " << stat_lookup_find_child / round_cnt << ", " << stat_lookup_failed / round_cnt << ", " << mxl << std::endl;
    std::cout << "BF Sorted Array: " << failed_cnt << " , " << retry_cnt << ", " << succ_cnt << ", cost time = " << sw.GetTimeInSeconds() << ", cycle/op = " << sw.GetTimeInCycles() / N << std::endl;
  }
  

}

void test_batched_art(const std::vector<uint64_t>& data) {
  uint64_t N = data.size();
  art_tree t;
  art_tree_init(&t);
  {
    StopWatch sw;
    PAPIMonitor _;
    uint64_t line = 1;
    for (uint64_t i = 0; i < N; i++) {
      art_insert(&t, (unsigned char*)(&data[i]), 8, (void*)line);
      line++;
    }  
    std::cout << "cost time = " << sw.GetTimeInSeconds() << ", cycle/op = " << sw.GetTimeInCycles() / N << std::endl;
  }
  {
    PAPIMonitor _;
    StopWatch sw;
    constexpr uint64_t BATCH_SIZE = kCommonBatchSize;
    uint64_t round_cnt = N / BATCH_SIZE * BATCH_SIZE; 
    uint64_t succ_cnt = 0, line = 1;

    for (uint64_t i = 0; i < round_cnt; i += BATCH_SIZE) {
      alignas(64) art_node* nodes[BATCH_SIZE];
      alignas(64) uint64_t depths[BATCH_SIZE], key_lens[BATCH_SIZE], results[BATCH_SIZE];
      alignas(64) const char* keys[BATCH_SIZE];
      (void)nodes;
      for (uint32_t j = 0; j < BATCH_SIZE; j++) {
        nodes[j] = t.root;
        depths[j] = 0;
        keys[j] = (const char*)(&data[i + j]);
        key_lens[j] = 8;
      }
      while (true) {
        int cnt = 0;
        for (uint32_t j = 0; j < BATCH_SIZE; j++) if (nodes[j]) {
          art_node **child;
          int prefix_len;
          art_node*& n = nodes[j];
          uint64_t& depth = depths[j];
          unsigned char* key = (unsigned char*)keys[j];
          int key_len = key_lens[j];
          if (j + 16 < BATCH_SIZE && nodes[j + 16]) _mm_prefetch (nodes[j + 16], _MM_HINT_NTA);
          // Might be a leaf
          if (IS_LEAF(n)) {
              n = (art_node*)LEAF_RAW(n);
              // Check if the expanded path matches
              if (!leaf_matches((art_leaf*)n, key, key_len, depth)) {
                  results[j] = (uint64_t) ((art_leaf*)n)->value;
                  nodes[j] = 0;
              }
          } else {
            cnt += 1;
            // Bail if the prefix does not match
            if (n->partial_len) {
                prefix_len = check_prefix(n, key, key_len, depth);
                if (prefix_len != std::min<uint64_t>(MAX_PREFIX_LEN, n->partial_len)) {
                  results[j] = -1;
                  nodes[j] = 0;
                }
                depth = depth + n->partial_len;
            }

            // Recursively search
            child = find_child(n, key[depth]);
            n = (child) ? *child : NULL;
            if (!child) results[j] = -1;
            depth++;  
          }
        }
        if (!cnt) {
          break;
        }
      }

      for (uint32_t j = 0; j < BATCH_SIZE; j++) {
        succ_cnt += results[j] == line;
        line++;
      }
      
    } 
    std::cout << "Batched ART: "  << succ_cnt << ", cost time = " << sw.GetTimeInSeconds() << ", cycle/op = " << sw.GetTimeInCycles() / N << std::endl;
  }

}

void test_batched_art_string(const std::vector<std::string>& data) {
  uint64_t N = data.size();
  art_tree t;
  art_tree_init(&t);
  {
    StopWatch sw;
    PAPIMonitor _;
    uint64_t line = 1;
    for (uint64_t i = 0; i < N; i++) {
      art_insert(&t, (unsigned char*)(data[i].data()), data[i].size() + 1, (void*)line);
      line++;
    }  
    std::cout << "cost time = " << sw.GetTimeInSeconds() << ", cycle/op = " << sw.GetTimeInCycles() / N << std::endl;
  }
  {
    PAPIMonitor _;
    StopWatch sw;
    constexpr uint64_t BATCH_SIZE = kCommonBatchSize;
    uint64_t round_cnt = N / BATCH_SIZE * BATCH_SIZE; 
    uint64_t succ_cnt = 0, line = 1;

    for (uint64_t i = 0; i < round_cnt; i += BATCH_SIZE) {
      alignas(64) art_node* nodes[BATCH_SIZE];
      alignas(64) uint64_t depths[BATCH_SIZE], key_lens[BATCH_SIZE], results[BATCH_SIZE];
      alignas(64) const char* keys[BATCH_SIZE];
      (void)nodes;
      for (uint32_t j = 0; j < BATCH_SIZE; j++) {
        nodes[j] = t.root;
        depths[j] = 0;
        keys[j] = data[i + j].data();
        key_lens[j] = data[i + j].size() + 1; 
      }
      while (true) {
        int cnt = 0;
        for (uint32_t j = 0; j < BATCH_SIZE; j++) if (nodes[j]) {
          art_node **child;
          int prefix_len;
          art_node*& n = nodes[j];
          uint64_t& depth = depths[j];
          unsigned char* key = (unsigned char*)keys[j];
          int key_len = key_lens[j];
          if (j + 16 < BATCH_SIZE && nodes[j + 16]) _mm_prefetch (nodes[j + 16], _MM_HINT_NTA);
          // Might be a leaf
          if (IS_LEAF(n)) {
              n = (art_node*)LEAF_RAW(n);
              // Check if the expanded path matches
              if (!leaf_matches((art_leaf*)n, key, key_len, depth)) {
                  results[j] = (uint64_t) ((art_leaf*)n)->value;
                  nodes[j] = 0;
              }
          } else {
            cnt += 1;
            // Bail if the prefix does not match
            if (n->partial_len) {
                prefix_len = check_prefix(n, key, key_len, depth);
                if (prefix_len != std::min<uint64_t>(MAX_PREFIX_LEN, n->partial_len)) {
                  results[j] = -1;
                  nodes[j] = 0;
                }
                depth = depth + n->partial_len;
            }

            // Recursively search
            child = find_child(n, key[depth]);
            n = (child) ? *child : NULL;
            if (!child) results[j] = -1;
            depth++;  
          }
        }
        if (!cnt) {
          break;
        }
      }

      for (uint32_t j = 0; j < BATCH_SIZE; j++) {
        succ_cnt += results[j] == line;
        line++;
      }
      
    } 
    std::cout << "Batched ART: "  << succ_cnt << ", cost time = " << sw.GetTimeInSeconds() << ", cycle/op = " << sw.GetTimeInCycles() / N << std::endl;
  }

}

struct Dataset {
  std::vector<uint64_t> data;
  std::vector<std::string> str_data;
  int type;
  std::string name;
};

Dataset read_uint64_from_file(std::string filepath, uint64_t N) {
  std::ifstream in(filepath, std::ios::binary);
  in.seekg (0, in.end);
  uint64_t length = in.tellg();
  in.seekg (0, in.beg);
  uint64_t realN = std::min(length / sizeof(uint64_t), N);
  std::vector<uint64_t> pre(realN);
  if (!in.read((char*)pre.data(), realN * sizeof(uint64_t))) {
    std::cerr << "ERROR!";
    std::abort();
  }

  std::vector<uint64_t> ret;
  ret.reserve(realN);
  phmap::flat_hash_set<uint64_t> ht;
  for (uint64_t i = 0; i < realN; i++) {
    if (ht.emplace(pre[i]).second) {
      ret.push_back(pre[i]);
    }
  }

  std::mt19937_64 rgen(0x20251011);
  std::shuffle(ret.begin(), ret.end(), rgen);
  Dataset d;
  d.data = std::move(ret);
  d.name = filepath;
  return d;
}

std::vector<Dataset> get_all_int64_datasets() {
  std::vector<Dataset> ret;
  ret.emplace_back(read_uint64_from_file("data/osm_cellids_200M_uint64", 2e8));  
  ret.emplace_back(read_uint64_from_file("data/osm_cellids_400M_uint64", 4e8));
  ret.emplace_back(read_uint64_from_file("data/osm_cellids_800M_uint64", 8e8));
  ret.emplace_back(read_uint64_from_file("data/books_200M_uint64", 2e8));
  ret.emplace_back(read_uint64_from_file("data/books_400M_uint64", 4e8));
  ret.emplace_back(read_uint64_from_file("data/books_600M_uint64", 6e8));
  ret.emplace_back(read_uint64_from_file("data/books_800M_uint64", 8e8));
  ret.emplace_back(read_uint64_from_file("data/fb_200M_uint64", 2e8));
  ret.emplace_back(read_uint64_from_file("data/lognormal_200M_uint64", 2e8));
  ret.emplace_back(read_uint64_from_file("data/uniform_sparse_200M_uint64", 2e8));
  ret.emplace_back(read_uint64_from_file("data/uniform_dense_200M_uint64", 2e8));
  ret.emplace_back(read_uint64_from_file("data/normal_200M_uint64", 2e8));
  ret.emplace_back(read_uint64_from_file("data/wiki_ts_200M_uint64", 2e8));
  return ret;
}

Dataset read_string_from_csv(std::string filepath, uint64_t N) {
  std::ifstream in(filepath);
  std::vector<std::string> ret;
  ret.reserve(N);
  phmap::flat_hash_set<std::string> ht;
  for (; ret.size() < N && !in.eof(); ) {
    std::string s;
    std::getline(in, s);
    auto title = s.substr(0, s.find(','));
    if (!ht.count(title)) {
      ht.emplace(title);
      ret.emplace_back(title);
    }
    
  }
  Dataset d;
  d.str_data = std::move(ret);
  d.name = filepath;
  return d;
}


Dataset read_string_from_dblp(std::string filepath, uint64_t N) {
  std::ifstream in(filepath);
  std::vector<std::string> ret;
  ret.reserve(N);
  int PRE = strlen("<title>");
  int SUF = strlen("</title>");
  phmap::flat_hash_set<std::string> ht;
  for (; ret.size() < N && !in.eof(); ) {
    std::string s;
    std::getline(in, s);
    if (s.substr(0, PRE) == "<title>") {
      auto title = s.substr(PRE, s.length() - PRE - SUF);
      if (title.length() <= 250 && title.length() > 0 && !ht.count(title)) {
        ht.emplace(title);
        ret.emplace_back(title);
      }
      
    }
  }
  Dataset d;
  d.str_data = std::move(ret);
  d.name = filepath;
  return d;
}


Dataset read_string_from_enwiki(std::string filepath, uint64_t N) {
  std::ifstream in(filepath);
  std::vector<std::string> ret;
  ret.reserve(N);
  phmap::flat_hash_set<std::string> ht;
  int cnt = 0;
  for (; ret.size() < N && !in.eof(); ) {
    std::string s;
    std::getline(in, s);
    cnt += 1;
    // if (cnt % 100000 == 0) {
    //   std::cout << cnt << " " << ht.size() << " " << s << std::endl;
    // }
    if (cnt > 1 && s.length() > 2) {
      auto title = s.substr(2, s.length() - 2);
      if (title.length() <= 250 && title.length() > 0 && !ht.count(title)) {
        ht.emplace(title);
        ret.emplace_back(title);
      }
    }
  }
  Dataset d;
  d.str_data = std::move(ret);
  d.name = filepath;
  return d;
}

int main() {

  // uint64_t N = 2e8;
  // auto dataset = gen_rand8_int(N); 
  // auto dataset = read_uint64_from_file("data/osm_cellids_200M_uint64", N);
  // auto dataset = read_uint64_from_file("data/books_200M_uint64", N);
  // auto dataset = read_uint64_from_file("data/wiki_ts_200M_uint64", N);
  // test_small_bf(N);
  // test_htable(2 * N);
  // test_bf(N);
  // test_logN_bf(N);
  // test_art(dataset.data);
  // test_bf_sorted_array(dataset.data);
  // test_insert_only_small_bf(N);
  // test_bf_trie(dataset.data);
  // test_bf_trie_batched(dataset.data);
  // test_batched_art(dataset.data);
  // test_hot(dataset.data);
  // return 0;
  // return 0;
  // {
  //   auto A = read_string_from_enwiki("/home/fangzhou/tmp/enwiki-20251001-all-titles",1e8);
  //   std::cout << "dataset name: " << A.name << std::endl;
  //   std::cout << "dataset size: " << A.str_data.size() << std::endl;
  //   test_art_string(A.str_data);
  //   test_bf_trie_string(A.str_data);
  //   test_bf_trie_batched_string(A.str_data); 
  //   test_batched_art_string(A.str_data);
  //   test_hot_string(A.str_data); 
  // }
  // {
  //   auto A = read_string_from_dblp("/home/fangzhou/tmp/dblp.xml",1e7);
  //   std::cout << "dataset name: " << A.name << std::endl;
  //   std::cout << "dataset size: " << A.str_data.size() << std::endl;
  //   test_bf_trie_batched_string(A.str_data); 
  //   test_batched_art_string(A.str_data);
  //   test_hot_string(A.str_data); 
  //   test_art_string(A.str_data);
  //   test_bf_trie_string(A.str_data);
  // }
  // {
  //   auto A =  read_string_from_csv("/home/fangzhou/datasets/reddit/users.csv",3e7);
  //   std::cout << "dataset name: " << A.name << std::endl;
  //   std::cout << "dataset size: " << A.str_data.size() << std::endl;
  //   test_batched_art_string(A.str_data);
  //   test_hot_string(A.str_data);
  //   test_bf_trie_string(A.str_data);
  //   test_art_string(A.str_data);
  //   test_bf_trie_batched_string(A.str_data);  
  // }

  // return 0;
  
  {
    auto all_datasets = get_all_int64_datasets();
    std::cout << "Read All datasets OK." << std::endl;
    for (auto ds : all_datasets) {
      std::cout << "dataset name: " << ds.name << std::endl;
      std::cout << "dataset size: " << ds.data.size() << std::endl;
      // test_art(ds.data);
      test_batched_art(ds.data);
      // test_hot(ds.data);
      // test_bf_trie(ds.data);
      // test_bf_sorted_array(ds.data);
      // test_bf_trie_batched(ds.data);
    }  
  }
  
}
