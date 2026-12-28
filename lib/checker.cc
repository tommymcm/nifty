#include "nifty/checker.hh"
#include "nifty/assert.hh"
#include "nifty/gumtree.hh"

#include <cstdlib>
#include <llvm/ADT/StringRef.h>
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
  this->id_matches = tree->id_matches;
  this->is_dirty = tree->is_dirty;
}

bool Match_Checker::is_valid_id(int id) {
  if (tree->node_ids.contains(id))
    return true;
  return false;
}

GumNode *Match_Checker::get_node_from_id(int id) {
  NIFTY_ASSERT(is_valid_id(id),
               "Cannot get the GumNode for an invalid GumNode ID");
  return tree->node_ids[id];
}

GumNode *Match_Checker::get_match_or_null(int id) {
  if (is_valid_id(id) && id_matches.contains(id) && is_valid_id(id_matches[id]))
    return get_node_from_id(id_matches[id]);
  return NULL;
}

GumNode *Match_Checker::get_match_or_null(GumNode *node) {
  return get_match_or_null(node->idx);
}

GumNode *Match_Checker::compute_lca() {
  // Walk each dirty node up to the root.
  llvm::DenseMap<int, unsigned> ancestor_count;
  for (int id : is_dirty) {
    GumNode *current = this->tree->node_ids[id];
    while (current) {
      ++ancestor_count[current->idx];
      current = current->parent;
    }
  }
  GumNode *src_root = this->tree->src;
  GumNode *lca = this->tree->src;
  for (GumNode *node : src_root->postorder()) {
    if (ancestor_count[node->idx] == is_dirty.size()) {
      lca = node;
      break; // postorder gives us deepest first
    }
  }
  if (lca->is_instr)
    lca = lca->parent;
  if (lca->is_block
      && (pred_size(lca->block) > 1 || succ_size(lca->block) > 1)) {
    lca = lca->parent;
  }

  return lca;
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
    this->add_local_matching(src_arg, tgt_arg);
  }
  // With arguments mapped, only local variables and basic blocks are left

  // Global variables are not matched, as they all need to be syntactically
  // equal in SRC and TGT
  this->match_local_values(src_node);
}

void Match_Checker::match_local_values(GumNode *node) {
  NIFTY_ASSERT(node,
               "GumNode passed to Match_Checker::match_local_values is NULL\n");
  int node_id = node->idx;
  int e_type = node->get_type();
  NIFTY_ASSERT(
      e_type != -1,
      "GumNode passed to Match_Checker::match_local_values does not have a valid type\n");
  // Map matches if it block or a non-void instruction
  if (e_type >= 1 && !node->get_value()->getType()->isVoidTy()) {
    if (GumNode *match = get_match_or_null(node))
      this->add_local_matching(node->get_value(), match->get_value());
    else
      this->add_local_unmatched(node->get_value());
  }
  // Recurse on children
  for (size_t i = 0; i < node->children.size(); i++)
    this->match_local_values(node->children[i]);
  return;
}

void Match_Checker::rematch_and_clean_values(
    llvm::DenseMap<int, int> &new_matches,
    llvm::DenseSet<int> &new_clean_nodes) {
  // TODO or NOT TODO : check whether a newly matched node was initially dirty.
  // Does one have to ignore a harmless mistake from the LLM? Same for the dirty
  // nodes.
  for (const auto &[src_id, tgt_id] : new_matches)
    id_matches[src_id] = tgt_id;

  for (int node_id : new_clean_nodes) {
    if (!is_valid_id(node_id)) {
      debugln(
          "There does not exist a GumNode with ID %d. Call of Match_Checker::rematch_and_clean_values is incomplete.",
          node_id);
      return;
    }
    std::cout << "Erasing " << node_id << std::endl;
    is_dirty.erase(node_id);
  }
}

void Match_Checker::add_local_naming(llvm::Value *val) {
  NIFTY_ASSERT(val,
               std::string("val passed in ") + __FUNCTION__ + " is NULL\n");
  if (val->getType()->isVoidTy())
    return;
  // If it has already been mapped before
  // Incorrect if the input code has variables with the same suffix
  if (llvm::StringRef(val->getNameOrAsOperand()).ends_with("__cocka2.tmp"))
    return;
  std::string new_name = std::to_string(this->counter++) + "__cocka2.tmp";
  val->setName(new_name);
}
void Match_Checker::add_local_matching(llvm::Value *src_val,
                                       llvm::Value *tgt_val) {
  NIFTY_ASSERT(src_val,
               std::string("src_val passed to ") + __FUNCTION__ + " is NULL\n");
  NIFTY_ASSERT(tgt_val,
               std::string("tgt_val passed to ") + __FUNCTION__ + " is NULL\n");
  NIFTY_ASSERT(
      !src_val->getType()->isVoidTy(),
      std::string("src_val passed to ") + __FUNCTION__ + "is of void type\n");

  this->add_local_naming(src_val);
  this->add_local_naming(tgt_val);
  // Check if the target value already has a name assigned
  if (llvm::StringRef(tgt_val->getNameOrAsOperand()).ends_with("__cocka2.tmp"))
    this->local_matches[src_val->getNameOrAsOperand()] =
        tgt_val->getNameOrAsOperand();
  else {
    std::string new_tgt_name =
        std::to_string(this->counter++) + "__tgt.cocka2.tmp";
    tgt_val->setName(new_tgt_name);
    this->local_matches[src_val->getNameOrAsOperand()] = new_tgt_name;
  }
}

void Match_Checker::add_local_unmatched(llvm::Value *src_val) {
  NIFTY_ASSERT(src_val,
               std::string("src_val passed to ") + __FUNCTION__ + " is NULL\n");
  NIFTY_ASSERT(
      !src_val->getType()->isVoidTy(),
      std::string("src_val passed to ") + __FUNCTION__ + "is of void type\n");
  this->add_local_naming(src_val);
  this->local_matches[src_val->getNameOrAsOperand()] = "<unmatched>";
  return;
}

bool Match_Checker::check_matching() {
  // Get the string mappings from <int, int> GumNode mappings
  this->match_values();
  // Number of dirty nodes must be at least 1
  if (is_dirty.size() && check_dirty())
    this->lca = this->compute_lca();
  else
    return false;
  return check_injective() && check_node(tree->src);
}
//@brief Check whether the ID -> ID mapping is injective
bool Match_Checker::check_injective() {
  llvm::DenseSet<int> seen(id_matches.size());
  for (const auto &[key, value] : id_matches) {
    if (seen.contains(value))
      return false;
    seen.insert(value);
  }
  return true;
}
//@brief Check if the dirty set contains only valid source IDs
bool Match_Checker::check_dirty() {
  for (int id : is_dirty) {
    if (!is_valid_id(id) || !get_node_from_id(id)->is_source)
      return false;
  }
  return true;
}

bool Match_Checker::check_node(GumNode *node) {
  NIFTY_ASSERT(
      node->get_type() != -1,
      "A GumNode passed to Match_Checker::check_node is not a region, not a block, and not an instruction\n");
  int node_id = node->idx;
  GumNode *match = get_match_or_null(node);
  if (!match)
    return false;
  if (node->get_type() != match->get_type())
    return false;

  // Skip check if LCA encountered; by assumption it is modified code, therefore
  // does not need to be validated.
  // TODO or not TODO: should one forgive matching mistakes inside LCA? E.g. a
  // region mapping to a basic block.
  if (node == this->lca)
    return true;

  // Only LCA can be dirty
  if (is_dirty.contains(node_id))
    return false;

  /*
     1. Check if children match to each other and have matching parents.
     2. Recurse checks on children.

  */
  if (node->children.size() != match->children.size())
    return false;

  // Check if children match correctly
  llvm::DenseSet<int> matched(node->children.size());
  for (size_t i = 0; i < node->children.size(); i++) {
    GumNode *child = node->children[i];
    GumNode *match_of_child = get_match_or_null(child);
    if (!match_of_child)
      return false;

    matched.insert(match_of_child->idx);
    // The parents must also be matched
    if (match_of_child->parent != match)
      return false;
  }
  // Children can only map injectively
  if (matched.size() < node->children.size())
    return false;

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

  llvm::Instruction *src_instr = instr->instr,
                    *tgt_instr = get_match_or_null(instr)->instr;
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

  llvm::SmallVector<std::pair<size_t, std::string>> map, rev_map;
  for (size_t i = 0; i < src_instr->getNumOperands(); i++) {
    llvm::Value *src_op = src_instr->getOperand(i);
    // Global values and function declarations always need to have the same
    // declaration
    // Renaming them is not necessary, as they must have the same name is source
    // and target
    if (auto *src_gv = llvm::dyn_cast<llvm::GlobalVariable>(src_op)) {
      llvm::GlobalVariable *tgt_gv =
          tgt_module->getGlobalVariable(src_gv->getNameOrAsOperand(), true);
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
      llvm::Function *tgt_gf =
          tgt_module->getFunction(src_gf->getNameOrAsOperand());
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
      std::string src_name = src_iv->getNameOrAsOperand();
      if (!this->local_matches.count(src_name))
        return false;
      std::string tgt_name = this->local_matches.lookup(src_name);
      map.emplace_back(i, tgt_name);
      rev_map.emplace_back(i, src_name);
    }

    // Function call argument
    if (auto *src_arg = llvm::dyn_cast<llvm::Argument>(src_op)) {
      std::string src_name = src_arg->getNameOrAsOperand();
      if (!this->local_matches.count(src_name))
        return false;
      std::string tgt_name = this->local_matches.lookup(src_name);
      map.emplace_back(i, tgt_name);
      rev_map.emplace_back(i, src_name);
    }

    // Basic Block
    if (auto *src_bb = llvm::dyn_cast<llvm::BasicBlock>(src_op)) {
      std::string src_name = src_bb->getNameOrAsOperand();
      if (!this->local_matches.count(src_name))
        return false;
      std::string tgt_name = this->local_matches.lookup(src_name);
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
  std::string src_orig_name = src_instr->getNameOrAsOperand();
  if (!src_instr->getType()->isVoidTy()) {
    std::string tgt_name = tgt_instr->getNameOrAsOperand();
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

  llvm::SmallVector<std::pair<size_t, std::string>> value_map, bb_map,
      rev_value_map, rev_bb_map;
  // Going through all phi tuples
  for (size_t i = 0; i < src_phi->getNumIncomingValues(); i++) {
    llvm::Value *src_val = src_phi->getIncomingValue(i);
    llvm::BasicBlock *src_bb = src_phi->getIncomingBlock(i);

    // Local variable
    if (auto *src_iv = llvm::dyn_cast<llvm::Instruction>(src_val)) {
      std::string src_name = src_iv->getNameOrAsOperand();
      if (!this->local_matches.count(src_name))
        return false;
      std::string tgt_name = this->local_matches.lookup(src_name);
      value_map.emplace_back(i, tgt_name);
      rev_value_map.emplace_back(i, src_name);
    }

    // Function call argument
    if (auto *src_arg = llvm::dyn_cast<llvm::Argument>(src_val)) {
      std::string src_name = src_arg->getNameOrAsOperand();
      if (!this->local_matches.count(src_name))
        return false;
      std::string tgt_name = this->local_matches.lookup(src_name);
      value_map.emplace_back(i, tgt_name);
      rev_value_map.emplace_back(i, src_name);
    }

    // Unlike the value, basic block must always be renamed
    std::string src_bb_name = src_bb->getNameOrAsOperand();
    if (!this->local_matches.count(src_bb_name))
      return false;
    std::string tgt_bb_name = this->local_matches.lookup(src_bb_name);
    bb_map.emplace_back(i, tgt_bb_name);
    rev_bb_map.emplace_back(i, src_bb_name);
  }

  // Record the names of the phi nodes themselves
  std::string src_orig_name = src_phi->getNameOrAsOperand();
  std::string tgt_name = tgt_phi->getNameOrAsOperand();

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

  // Mapping the value itself
  src_phi->setName(tgt_name);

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
    auto [idx, src_name] = rev_bb_map[i];
    src_phi->getIncomingBlock(idx)->setName(src_name);
  }

  // Rename the instruction itself to original value
  src_phi->setName(src_orig_name);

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

  llvm::SmallVector<std::string> bb_map, rev_bb_map;

  // Non-default basic blocks
  for (auto &Case : src_sw->cases()) {
    std::string src_bb_name = Case.getCaseSuccessor()->getNameOrAsOperand();
    if (!this->local_matches.count(src_bb_name))
      return false;
    std::string tgt_bb_name = this->local_matches.lookup(src_bb_name);
    bb_map.push_back(tgt_bb_name);
    rev_bb_map.push_back(src_bb_name);
  }

  // Condition variable
  std::string src_cond_name, tgt_cond_name;
  llvm::Value *src_cond = src_sw->getCondition();

  // Local variable
  if (auto *src_iv = llvm::dyn_cast<llvm::Instruction>(src_cond)) {
    src_cond_name = src_iv->getNameOrAsOperand();
    if (!this->local_matches.count(src_cond_name))
      return false;
    tgt_cond_name = this->local_matches.lookup(src_cond_name);
    src_iv->setName(tgt_cond_name);
  }

  // Function call argument
  if (auto *src_arg = llvm::dyn_cast<llvm::Argument>(src_cond)) {
    src_cond_name = src_arg->getNameOrAsOperand();
    if (!this->local_matches.count(src_cond_name))
      return false;
    tgt_cond_name = this->local_matches.lookup(src_cond_name);
    src_arg->setName(tgt_cond_name);
  }

  // Default BB
  std::string src_def_name = src_sw->getDefaultDest()->getNameOrAsOperand();
  if (!this->local_matches.count(src_def_name))
    return false;
  std::string tgt_def_name = this->local_matches.lookup(src_def_name);

  // Map all non-default BBs
  for (size_t i = 0; i < bb_map.size(); i++) {
    auto &Case = *(src_sw->case_begin() + i);
    llvm::BasicBlock *src_bb = Case.getCaseSuccessor();
    std::string tgt_bb_name = bb_map[i];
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
    std::string src_bb_name = rev_bb_map[i];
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