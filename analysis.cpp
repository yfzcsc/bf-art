#include <bits/stdc++.h>
using namespace std;


int main(int argc, char** argv) {
  if (argc <= 1) {
    std::cerr << "Usage: <filename>" << std::endl;
    exit(-1);
  }
  std::string file = argv[1];
  std::ifstream in(file);
  std::map<std::string, std::map<std::string, int>> cycles;
  std::string dataset_name;
  std::string trie_name;
  std::set<std::string> indexes;
  indexes.emplace("Art");
  indexes.emplace("Hot");
  indexes.emplace("Art Batched");
  indexes.emplace("BF Trie");
  indexes.emplace("BF Trie String");
  indexes.emplace("BF Trie Batched");
  indexes.emplace("BF Trie Batched String");
  while(!in.eof()) {
    std::string s;
    std::getline(in, s);
    auto p = s.find(":");
    if (p == std::string::npos) {
      continue;
    }
    auto title = s.substr(0, p);
    if (title == "dataset name") {
      dataset_name = s.substr(p, s.length() - p);
    } else if (indexes.count(title)) {
      auto cycle_op_p = s.find("cycle/op = ") + std::string("cycle/op = ").length();
      int num = 0;
      std::stringstream ss(s.substr(cycle_op_p, s.length() - cycle_op_p));
      ss >> num;
      cycles[dataset_name][title] = num;
    }
  }

  for (auto d : cycles) {
    std::cout << d.first << std::endl; 
    
    for (auto t : d.second) {
      std::cout << t.first << ": " <<t.second << "\t";
    }
    std::cout << std::endl;
  }
}