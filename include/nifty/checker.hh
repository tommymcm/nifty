#ifndef NIFTY_CHECKER_H
#define NIFTY_CHECKER_H

#include "nifty/gumtree.hh"
#include <cstdlib>

/*
    Matching checker
    Such a procedure allows one to portfolio different matching strategies.



*/
namespace nifty {

struct Match_Checker {
  GumTree *tree;
  GumNode *lca;
  llvm::DenseMap<llvm::Value *, llvm::Value *> value_matches;

  Match_Checker(GumTree *tree, GumNode *lca);

  /*
  @brief
    Verifies whether the given SRC and TGT GumTree matchings correctly classify
  clean code as clean. The matching of the whole tree is required.
  */
  void match_values();
  void match_local_values(GumNode *node);
  bool check_matching();
  bool check_node(GumNode *node);
  bool check_instr(GumNode *instr);
};
} // namespace nifty
#endif