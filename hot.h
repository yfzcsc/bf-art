#pragma once
#include<memory>

template<typename KeyType>
class HotTrie {
 public:
  HotTrie();

  ~HotTrie();

  void Insert(const KeyType& key);

  bool Lookup(const KeyType& key);
 private:
  class Impl;
  std::unique_ptr<Impl> pimpl;
};

using HotTrie8B = HotTrie<uint64_t>;
using HotTrieString = HotTrie<const char*>;