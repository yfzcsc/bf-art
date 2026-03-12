#include "base.h"

#include <cmath>
#include <cstring>
#include <cstdint>
#include <iostream>
#include <vector>

#include "cuckoofilter/src/cuckoofilter.h"
#define BF_RESTRICT __restrict__

namespace bloom_filters {

template<int BPK>
class CuckooFilter64 {
public:
	const uint32_t MAX_NUM_BLOCKS = (1 << 24);
	static constexpr auto MIN_NUM_BITS = 512;
	static constexpr auto SIMD_BATCH_SIZE = 32;
	static constexpr auto SIMD_ALIGNMENT = 64;


public:
	explicit CuckooFilter64(size_t n_key, uint32_t n_bits_per_key) : filter_(n_key), bpk_(n_bits_per_key) {
	}

	CuckooFilter64& operator=(CuckooFilter64&& filter) {
		filter_ = std::move(filter.filter_);
		bpk_ = filter.bpk_;
		return *this;
	}

	CuckooFilter64(CuckooFilter64&& filter) : filter_(std::move(filter.filter_)) {
		bpk_ = filter.bpk_;
	}

public:

  void InsertOnceHashed(uint64_t key) {
		filter_.AddHashed(key);
	}
	
	bool LookupOnceHashed(uint64_t key) {
		return filter_.ContainHashed(key) == cuckoofilter::Ok;
	}

	
	void Prefetch(uint64_t key) {
		filter_.Prefetch(key);
	}

	uint64_t GetSize() const {
		return filter_.SizeInBytes() / 1024;
	}

	
	void PrintStats() {
	}
  private:
  cuckoofilter::CuckooFilter<uint64_t, BPK> filter_;
	int bpk_;

};
} // namespace bloom_filters