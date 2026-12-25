#ifndef NIFTY_CHECKER_H
#define NIFTY_CHECKER_H

#include "nifty/gumtree.hh"
#include <cstdlib>
#include <llvm/IR/Instructions.h>

/*
    Matching checker
    Such a procedure allows one to portfolio different matching strategies.



*/
namespace nifty {

struct Match_Checker {
  GumTree *tree;
  GumNode *lca;
  llvm::DenseMap<llvm::StringRef, llvm::StringRef> local_matches;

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
  bool check_phi(llvm::Instruction *src_instr, llvm::Instruction *tgt_instr);
  bool check_switch(llvm::Instruction *src_instr, llvm::Instruction *tgt_instr);
};
} // namespace nifty
#endif