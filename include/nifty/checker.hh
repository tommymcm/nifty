#ifndef NIFTY_CHECKER_H
#define NIFTY_CHECKER_H

#include "nifty/gumtree.hh"
#include <cstdlib>
#include <llvm/ADT/StringMap.h>
#include <llvm/IR/Instructions.h>

/*
    Matching checker
    Such a procedure allows one to portfolio different matching strategies.
*/
namespace nifty {

struct Match_Checker {
  GumTree *tree;
  GumNode *lca;
  llvm::StringMap<std::string> local_matches;
  llvm::DenseMap<int, int> id_matches;
  llvm::DenseSet<int> is_dirty;
  size_t counter = 0;

  Match_Checker(GumTree *tree, GumNode *lca);

  /*
  @brief
    Verifies whether the given SRC and TGT GumTree matchings correctly classify
  clean code as clean. The matching of the whole tree is required.
  */
  bool is_valid_id(int id);
  GumNode *get_node_from_id(int id);
  GumNode *get_match_or_null(int id);
  GumNode *get_match_or_null(GumNode *node);
  GumNode *compute_lca();
  void match_values();
  void match_local_values(GumNode *node);
  void rematch_and_clean_values(llvm::DenseMap<int, int> &new_local_matches, llvm::DenseSet<int> &new_clean_nodes);
  void add_local_matching(llvm::Value *src, llvm::Value *tgt);
  void add_local_unmatched(llvm::Value *src);
  void add_local_naming(llvm::Value *val);
  bool check_matching();
  bool check_injective();
  bool check_dirty();
  bool check_node(GumNode *node);
  bool check_instr(GumNode *instr);
  bool check_phi(llvm::Instruction *src_instr, llvm::Instruction *tgt_instr);
  bool check_switch(llvm::Instruction *src_instr, llvm::Instruction *tgt_instr);
};
} // namespace nifty
#endif