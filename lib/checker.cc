#include "nifty/checker.hh"
#include "nifty/assert.hh"
#include "nifty/gumtree.hh"

#include <cstdlib>
#include <llvm/Analysis/RegionInfo.h>
#include <llvm/IR/Instruction.h>
#include <llvm/Transforms/Utils/ValueMapper.h>

namespace nifty {

// Constructor
Match_Checker::Match_Checker(GumTree *tree, GumNode *lca) {
  NIFTY_ASSERT(tree, "Match_Checker needs a non-null GumTree\n");
  NIFTY_ASSERT(lca, "Match_Checker needs a non-null LCA\n");
  NIFTY_ASSERT(tree->src,
               "GumTree passed to Match_Checker has NULL src pointer\n");
  NIFTY_ASSERT(tree->dst,
               "GumTree passed to Match_Checker has NULL dst pointer\n");
  NIFTY_ASSERT(tree->src->match,
               "Roots of the GumTree passed to Match_Checker are unmatched\n");
  this->tree = tree;
  this->lca = lca;
}

void Match_Checker::match_values() {
  // First match function arguments
  GumNode *src_node = this->tree->src;
  GumNode *tgt_node = this->tree->dst;
  llvm::Region *src_region = src_node->region;
  llvm::Region *tgt_region = tgt_node->region;
  NIFTY_ASSERT(src_region,
               "The root of the source GumTree does has region field NULL\n");
  NIFTY_ASSERT(tgt_region,
               "The root of the target GumTree does has region field NULL\n");

  llvm::Function *src_fun = src_region->getEntry()->getParent(),
                 *tgt_fun = tgt_region->getEntry()->getParent();

  NIFTY_ASSERT(
      src_fun->arg_size() == tgt_fun->arg_size(),
      "Source and Target functions do not have the same # of arguments in Match_Checker::match_values(). This must not be the case due to initial check of functions signatures!");

  for (size_t i = 0; i < src_fun->arg_size(); i++) {
    llvm::Argument *src_arg = src_fun->getArg(i), *tgt_arg = tgt_fun->getArg(i);
    this->local_matches[src_arg->getName()] = tgt_arg->getName();
    // this->value_matches[src_arg] = tgt_arg;
  }
  // With arguments mapped, only local variables and basic blocks are left

  // Global variables are not matched, as they all need to be syntactically
  // equal in SRC and TGT
  this->match_local_values(src_node);
}

void Match_Checker::match_local_values(GumNode *node) {
  NIFTY_ASSERT(node,
               "GumNode passed to Match_Checker::match_local_values is NULL\n");
  int e_type = node->get_type();
  NIFTY_ASSERT(
      e_type != -1,
      "GumNode passed to Match_Checker::match_local_values does not have a valid type\n");
  // Map matches if it block or an instruction
  if (e_type >= 1) {
    if (!node->match)
      this->local_matches[node->get_value()->getName()] =
          llvm::StringRef("<unmatched>");

    // this->value_matches[node->get_value()] = node->match->get_value();
    this->local_matches[node->get_value()->getName()] =
        node->match->get_value()->getName();
  }
  // Recurse on children
  for (size_t i = 0; i < node->children.size(); i++)
    this->match_local_values(node->children[i]);
  return;
}

bool Match_Checker::check_matching() {
  this->match_values();
  return check_node(tree->src);
}

bool Match_Checker::check_node(GumNode *node) {
  NIFTY_ASSERT(
      node->get_type() != -1,
      "A GumNode passed to Match_Checker::check_node is not a region, not a block, and not an instruction\n");

  if (!node->match)
    return false;
  if (node->get_type() != node->match->get_type())
    return false;

  // Skip check if LCA encountered; by assumption it is modified code, therefore
  // does not need to be validated.
  if (node == this->lca)
    return true;

  // Only LCA can be dirty
  if (node->dirty)
    return false;

  /*
     1. Check if children match to each other and have matching parents.
     2. Recurse checks on children.

  */
  GumNode *match = node->match;
  if (node->children.size() != match->children.size())
    return false;

  // Check match
  for (size_t i = 0; i < node->children.size(); i++) {
    GumNode *child = node->children[i], *match_child = child->match;
    if (child != match_child->match || match != match_child->parent)
      return false;
  }

  // Recurse on children
  for (size_t i = 0; i < node->children.size(); i++) {
    if (!check_node(node->children[i]))
      return false;
  }

  // Instructions require further checks
  if (node->is_instr)
    return check_instr(node);
  else
    return true;
}

bool Match_Checker::check_instr(GumNode *instr) {
  NIFTY_ASSERT(instr->is_instr,
               std::string("GumNode passed to ") + __FUNCTION__
                   + std::string(" is not an instruction\n"));

  llvm::Instruction *src_instr = instr->instr, *tgt_instr = instr->match->instr;
  NIFTY_ASSERT(src_instr,
               "GumNode for a source instruction has a null instruction\n ");
  NIFTY_ASSERT(tgt_instr,
               "GumNode for a target instruction has a null instruction\n ");

  if (src_instr->getNumOperands() != tgt_instr->getNumOperands())
    return false;

  llvm::Module *src_module = src_instr->getModule(),
               *tgt_module = tgt_instr->getModule();

  // Check the syntactic equality of instructions after mapping variable names

  // Phi nodes and switches need special care
  if (auto *src_phi = llvm::dyn_cast<llvm::PHINode>(src_instr))
    return check_phi(src_instr, tgt_instr);
  if (auto *src_sw = llvm::dyn_cast<llvm::SwitchInst>(src_instr))
    return check_switch(src_instr, tgt_instr);

  llvm::SmallVector<std::pair<size_t, llvm::StringRef>> map, rev_map;
  for (size_t i = 0; i < src_instr->getNumOperands(); i++) {
    llvm::Value *src_op = src_instr->getOperand(i);
    // Global values and function declarations always need to have the same
    // declaration
    // Renaming them is not necessary, as they must have the same name is source
    // and target
    if (auto *src_gv = llvm::dyn_cast<llvm::GlobalVariable>(src_op)) {
      llvm::GlobalVariable *tgt_gv =
          tgt_module->getGlobalVariable(src_gv->getName(), true);
      // Some changes in declarations are refined only in one direction
      // E.g. 8 -> 16 ok, but not 16 -> 8
      if (tgt_gv) {
        std::string src_decl, tgt_decl;
        llvm::raw_string_ostream src_str(src_decl), tgt_str(tgt_decl);
        src_gv->print(src_str);
        tgt_gv->print(tgt_str);
        if (src_decl != tgt_decl)
          return false;
      } else
        return false;
    }

    // Function call, the signature only needs to be checked if it is a
    // declaration. Otherwise, Cocka2 runs a validation check on the function.
    if (auto *src_gf = llvm::dyn_cast<llvm::Function>(src_op)) {
      llvm::Function *tgt_gf = tgt_module->getFunction(src_gf->getName());
      if (!tgt_gf)
        return false;
      size_t num_decls = src_gf->isDeclaration() + tgt_gf->isDeclaration();
      if (num_decls == 1)
        return false;
      if (num_decls == 2) {
        std::string src_decl, tgt_decl;
        llvm::raw_string_ostream src_str(src_decl), tgt_str(tgt_decl);
        src_gf->print(src_str);
        tgt_gf->print(tgt_str);
        if (src_decl != tgt_decl)
          return false;
      }
    }

    // Local variable
    if (auto *src_iv = llvm::dyn_cast<llvm::Instruction>(src_op)) {
      llvm::StringRef src_name = src_iv->getName();
      if (!this->local_matches.count(src_name))
        return false;
      llvm::StringRef tgt_name = this->local_matches.lookup(src_name);
      map.emplace_back(i, tgt_name);
      rev_map.emplace_back(i, src_name);
    }

    // Function call argument
    if (auto *src_arg = llvm::dyn_cast<llvm::Argument>(src_op)) {
      llvm::StringRef src_name = src_arg->getName();
      if (!this->local_matches.count(src_name))
        return false;
      llvm::StringRef tgt_name = this->local_matches.lookup(src_name);
      map.emplace_back(i, tgt_name);
      rev_map.emplace_back(i, src_name);
    }

    // Basic Block
    if (auto *src_bb = llvm::dyn_cast<llvm::BasicBlock>(src_op)) {
      llvm::StringRef src_name = src_bb->getName();
      if (!this->local_matches.count(src_name))
        return false;
      llvm::StringRef tgt_name = this->local_matches.lookup(src_name);
      map.emplace_back(i, tgt_name);
      rev_map.emplace_back(i, src_name);
    }
  }

  // Mapping all operands
  for (size_t i = 0; i < map.size(); i++) {
    auto [idx, tgt_name] = map[i];
    src_instr->getOperand(idx)->setName(tgt_name);
  }
  // Mapping the value itself
  llvm::StringRef src_orig_name = src_instr->getName();
  if (!src_instr->getType()->isVoidTy()) {
    llvm::StringRef tgt_name = tgt_instr->getName();
    src_instr->setName(tgt_name);
  }

  // All cases covered -> check syntactic equality of instructions
  std::string src_instr_str, tgt_instr_str;
  llvm::raw_string_ostream src_str(src_instr_str), tgt_str(tgt_instr_str);
  src_instr->print(src_str);
  tgt_instr->print(tgt_str);
  if (src_instr_str != tgt_instr_str)
    return false;

  // Rename the values back
  for (size_t i = 0; i < rev_map.size(); i++) {
    auto [idx, src_name] = rev_map[i];
    src_instr->getOperand(idx)->setName(src_name);
  }

  // Rename the instruction itself to original value
  if (!src_instr->getType()->isVoidTy())
    src_instr->setName(src_orig_name);

  return true;
}

bool Match_Checker::check_phi(llvm::Instruction *src_instr,
                              llvm::Instruction *tgt_instr) {
  NIFTY_ASSERT(
      src_instr && tgt_instr,
      "src_instr and tgt_instr to Match_Checker::check_phi cannot be NULL\n");

  llvm::PHINode *src_phi = llvm::dyn_cast<llvm::PHINode>(src_instr),
                *tgt_phi = llvm::dyn_cast<llvm::PHINode>(tgt_instr);
  NIFTY_ASSERT(
      src_phi,
      "src_instr passed to Match_Checker::check_phi must be a phi instruction\n");

  if (!tgt_phi
      || src_phi->getNumIncomingValues() != tgt_phi->getNumIncomingValues())
    return false;

  llvm::SmallVector<std::pair<size_t, llvm::StringRef>> value_map, bb_map,
      rev_value_map, rev_bb_map;
  // Going through all phi tuples
  for (size_t i = 0; i < src_phi->getNumIncomingValues(); i++) {
    llvm::Value *src_val = src_phi->getIncomingValue(i);
    llvm::BasicBlock *src_bb = src_phi->getIncomingBlock(i);

    // Local variable
    if (auto *src_iv = llvm::dyn_cast<llvm::Instruction>(src_val)) {
      llvm::StringRef src_name = src_iv->getName();
      if (!this->local_matches.count(src_name))
        return false;
      llvm::StringRef tgt_name = this->local_matches.lookup(src_name);
      value_map.emplace_back(i, tgt_name);
      rev_value_map.emplace_back(i, src_name);
    }

    // Function call argument
    if (auto *src_arg = llvm::dyn_cast<llvm::Argument>(src_val)) {
      llvm::StringRef src_name = src_arg->getName();
      if (!this->local_matches.count(src_name))
        return false;
      llvm::StringRef tgt_name = this->local_matches.lookup(src_name);
      value_map.emplace_back(i, tgt_name);
      rev_value_map.emplace_back(i, src_name);
    }

    // Unlike the value, basic block must always be renamed
    llvm::StringRef src_bb_name = src_bb->getName();
    if (!this->local_matches.count(src_bb_name))
      return false;
    llvm::StringRef tgt_bb_name = this->local_matches.lookup(src_bb_name);
    bb_map.emplace_back(i, tgt_bb_name);
    rev_bb_map.emplace_back(i, src_bb_name);
  }

  // Mapping all values
  for (size_t i = 0; i < value_map.size(); i++) {
    auto [idx, tgt_name] = value_map[i];
    src_phi->getIncomingValue(idx)->setName(tgt_name);
  }

  // Mapping all basic blocks
  for (size_t i = 0; i < bb_map.size(); i++) {
    auto [idx, tgt_name] = bb_map[i];
    src_phi->getIncomingBlock(idx)->setName(tgt_name);
  }

  // Check syntactically equal
  std::string src_phi_str, tgt_phi_str;
  llvm::raw_string_ostream src_str(src_phi_str), tgt_str(tgt_phi_str);
  src_phi->print(src_str);
  tgt_phi->print(tgt_str);
  if (src_phi_str != tgt_phi_str)
    return false;

  // Remapping all values
  for (size_t i = 0; i < rev_value_map.size(); i++) {
    auto [idx, src_name] = rev_value_map[i];
    src_phi->getIncomingValue(idx)->setName(src_name);
  }

  // Remapping all basic blocks
  for (size_t i = 0; i < rev_bb_map.size(); i++) {
    auto [idx, src_name] = bb_map[i];
    src_phi->getIncomingBlock(idx)->setName(src_name);
  }

  return true;
}

bool Match_Checker::check_switch(llvm::Instruction *src_instr,
                                 llvm::Instruction *tgt_instr) {
  NIFTY_ASSERT(
      src_instr && tgt_instr,
      "src_instr and tgt_instr to Match_Checker::check_switch cannot be NULL\n");

  llvm::SwitchInst *src_sw = llvm::dyn_cast<llvm::SwitchInst>(src_instr),
                   *tgt_sw = llvm::dyn_cast<llvm::SwitchInst>(tgt_instr);
  NIFTY_ASSERT(
      src_sw,
      "src_instr passed to Match_Checker::check_swithc must be a switch instruction\n");

  if (!tgt_sw || src_sw->getNumCases() != tgt_sw->getNumCases())
    return false;

  llvm::SmallVector<llvm::StringRef> bb_map, rev_bb_map;

  // Non-default basic blocks
  for (auto &Case : src_sw->cases()) {
    llvm::StringRef src_bb_name = Case.getCaseSuccessor()->getName();
    if (!this->local_matches.count(src_bb_name))
      return false;
    llvm::StringRef tgt_bb_name = this->local_matches.lookup(src_bb_name);
    bb_map.push_back(tgt_bb_name);
    rev_bb_map.push_back(src_bb_name);
  }

  // Condition variable
  llvm::StringRef src_cond_name, tgt_cond_name;
  llvm::Value *src_cond = src_sw->getCondition();

  // Local variable
  if (auto *src_iv = llvm::dyn_cast<llvm::Instruction>(src_cond)) {
    llvm::StringRef src_cond_name = src_iv->getName();
    if (!this->local_matches.count(src_cond_name))
      return false;
    llvm::StringRef tgt_cond_name = this->local_matches.lookup(src_cond_name);
    src_iv->setName(tgt_cond_name);
  }

  // Function call argument
  if (auto *src_arg = llvm::dyn_cast<llvm::Argument>(src_cond)) {
    llvm::StringRef src_cond_name = src_arg->getName();
    if (!this->local_matches.count(src_cond_name))
      return false;
    llvm::StringRef tgt_cond_name = this->local_matches.lookup(src_cond_name);
    src_arg->setName(tgt_cond_name);
  }

  // Default BB
  llvm::StringRef src_def_name = src_sw->getDefaultDest()->getName();
  if (!this->local_matches.count(src_def_name))
    return false;
  llvm::StringRef tgt_def_name = this->local_matches.lookup(src_def_name);

  // Map all non-default BBs
  for (size_t i = 0; i < bb_map.size(); i++) {
    auto &Case = *(src_sw->case_begin() + i);
    llvm::BasicBlock *src_bb = Case.getCaseSuccessor();
    llvm::StringRef tgt_bb_name = bb_map[i];
    src_bb->setName(tgt_bb_name);
  }

  // Map the condition if needed
  if (!src_cond_name.empty())
    src_cond->setName(tgt_cond_name);

  // Map the default BB
  src_sw->getDefaultDest()->setName(tgt_def_name);

  // Check syntactically equal
  std::string src_sw_str, tgt_sw_str;
  llvm::raw_string_ostream src_str(src_sw_str), tgt_str(tgt_sw_str);
  src_sw->print(src_str);
  tgt_sw->print(tgt_str);
  if (src_sw_str != tgt_sw_str)
    return false;

  // Revmap non-default BBs
  for (size_t i = 0; i < rev_bb_map.size(); i++) {
    llvm::StringRef src_bb_name = rev_bb_map[i];
    auto &Case = *(src_sw->case_begin() + i);
    Case.getCaseSuccessor()->setName(src_bb_name);
  }

  // Revmap the condition if needed
  if (!src_cond_name.empty())
    src_sw->getCondition()->setName(src_cond_name);

  // Revmap the default BB
  src_sw->getDefaultDest()->setName(src_def_name);

  return true;
}
} // namespace nifty