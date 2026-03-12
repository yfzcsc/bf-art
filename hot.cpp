#include <mmintrin.h>
#include "indexes/hot/libs/hot/single-threaded/include/hot/singlethreaded/HOTSingleThreaded.hpp"
#include <idx/contenthelpers/IdentityKeyExtractor.hpp>
#include <idx/contenthelpers/PairPointerKeyExtractor.hpp>
#include <idx/contenthelpers/KeyComparator.hpp>
#include <idx/contenthelpers/OptionalValue.hpp>
#include "hot.h"

template<typename KeyType>
class HotTrie<KeyType>::Impl {
 public:
  void Insert(const KeyType& key) {
    trie.insert(key);
  }

  bool Lookup(const KeyType& key) {
    return trie.lookup(key).mIsValid;
  }
 private:
  hot::singlethreaded::HOTSingleThreaded<KeyType, idx::contenthelpers::IdentityKeyExtractor> trie;
};

template<typename KeyType>
void HotTrie<KeyType>::Insert(const KeyType& key) {
  return pimpl->Insert(key);
}

template<typename KeyType>
bool HotTrie<KeyType>::Lookup(const KeyType& key) {
  return pimpl->Lookup(key);
}


template<typename KeyType>
HotTrie<KeyType>::HotTrie() {
  pimpl = std::make_unique<Impl>();
}


template<typename KeyType>
HotTrie<KeyType>::~HotTrie() = default;

template class HotTrie<uint64_t>;
template class HotTrie<const char*>;