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
  // In case different number of arguments, leave all of them unmatched               
  if(src_fun->arg_size() != tgt_fun->arg_size()) return;
  for(size_t i = 0; i<src_fun->arg_size(); i++){
    llvm::Argument *src_arg = src_fun->getArg(i), *tgt_arg = tgt_fun->getArg(i);
    this->value_matches[src_arg] = tgt_arg;
  }
  // With arguments mapped, only local variables and basic blocks are left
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
  if (node->match)
    this->value_matches[node->get_value()] = node->match->get_value();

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

  llvm::ValueToValueMapTy map;
  llvm::Instruction *mapped_src = src_instr->clone();
  llvm::Module *src_module = src_instr->getModule(),
               *tgt_module = tgt_instr->getModule();
  /* TODO
  * 1.Map global values, as src and tgt functions reside in different modules.
    Those need to be mapped syntactically
    2. This means that only labels, instructions, and global values need to be
  mapped
  */
  for (size_t i = 0; i < src_instr->getNumOperands(); i++) {
    llvm::Value *src_op = src_instr->getOperand(i);
    NIFTY_ASSERT(
        src_op,
        "An operand of a source instruction is NULL; cannot be the case with valid IR\n");

    // The first three cases are arguments, local variables (from instructions),
    // and basic blocks, both of which inherit from llvm::Value and therefore
    // matches can be deducted from the GumTree
    if (auto *src_arg = llvm::dyn_cast<llvm::Argument>(src_op)) {
      llvm::Value *tgt_arg = this->value_matches.lookup(src_op);
      if (tgt_arg && src_arg->getType() == tgt_arg->getType())
        map[src_op] = tgt_arg;
    }

    if (auto *src_bb = llvm::dyn_cast<llvm::BasicBlock>(src_op)) {
      llvm::Value *tgt_bb = this->value_matches.lookup(src_op);
      if (tgt_bb) 
        map[src_bb] = tgt_bb;
    }

    if (auto *src_iv = llvm::dyn_cast<llvm::Instruction>(src_op)) {
      llvm::Value *tgt_iv = this->value_matches.lookup(src_op);
      if (tgt_iv && src_iv->getType() == tgt_iv->getType()) 
        map[src_op] = tgt_iv;
    }

    if (auto *src_gv = llvm::dyn_cast<llvm::GlobalVariable>(src_op)) {
      llvm::GlobalVariable *tgt_gv =
          tgt_module->getGlobalVariable(src_gv->getName(), true);
      // Compare value types, since it is not done in the isIdenticalTo call
      if (tgt_gv && src_gv->getValueType() == tgt_gv->getValueType()) 
        map[src_op] = tgt_gv;
    }

    if (auto *src_gf = llvm::dyn_cast<llvm::Function>(src_op)) {
      llvm::Function *tgt_gf = tgt_module->getFunction(src_gf->getName());
      // Check if functions have the same signature
      if (tgt_gf && src_gf->getFunctionType() == tgt_gf->getFunctionType()
          && src_gf->getCallingConv() == tgt_gf->getCallingConv()
          && src_gf->getAttributes() == tgt_gf->getAttributes()) {
        map[src_op] = tgt_gf;
      }
    }
  }

  llvm::RemapInstruction(mapped_src, map, llvm::RF_IgnoreMissingLocals);
  bool is_same = mapped_src->isIdenticalTo(tgt_instr);
  mapped_src->deleteValue();
  return is_same;
}
} // namespace nifty