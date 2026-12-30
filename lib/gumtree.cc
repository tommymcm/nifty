#include <llvm/ADT/BreadthFirstIterator.h>
#include <llvm/ADT/Hashing.h>
#include <llvm/ADT/PostOrderIterator.h>
#include <llvm/ADT/STLExtras.h>
#include <llvm/ADT/SetOperations.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/ADT/SmallVectorExtras.h>
#include <llvm/Analysis/RegionInfo.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Instructions.h>

#include "nifty/assert.hh"
#include "nifty/cast.hh"
#include "nifty/diff.hh"
#include "nifty/gumtree.hh"
#include "nifty/perf.hh"
#include "nifty/regions.hh"

#include <chrono>
#include <iostream>

using namespace std::chrono;

namespace nifty {

// ====---- GumNode auxillary functions ----====//

void get_instruction_gumnodes(llvm::DenseSet<GumNode *> *nodes, GumNode *node) {
  if (node->is_instr)
    nodes->insert(node);

  for (GumNode *child : node->children) {
    get_instruction_gumnodes(nodes, child);
  }
}
// ====---- Hash ----==== //
static const uint64_t SMALL_PRIME = 31;

static inline uint64_t combine_hash(const uint64_t h, const uint64_t v) {
  return h * SMALL_PRIME + v;
}

static uint64_t compute_hash(
    const llvm::DenseMap<llvm::Value *, uint64_t> &cache,
    llvm::BasicBlock *block) {
  uint64_t h = 0;
  //  for (llvm::Instruction &inst : *block)
  //    h = combine_hash(h, cache.lookup(&inst));
  h = combine_hash(h, block->isEntryBlock() ? 1 : 0);
  llvm::Instruction *term = block->getTerminator();
  // h = combine_hash(h, cache.lookup(term));

  // Encode number of predecessors
  h = combine_hash(h, llvm::pred_size(block));

  // Encode predecessors' hashes
  for (auto *pred : llvm::predecessors(block)) {
    h = combine_hash(h, cache.lookup(pred));
    llvm::Instruction *pred_term = pred->getTerminator();
    if (auto *cond_br = dyn_cast<llvm::CondBrInst>(pred_term)) {
      if (block == pred_term->getSuccessor(0)) // true branch
        h = combine_hash(h, 1);
      if (block == pred_term->getSuccessor(1))
        h = combine_hash(h, 2);
    }
    // Hash based on the constant value being switched on
    // Default case has all the values hashed in increasing order, since it
    // cannot be equal
    if (auto *sw = dyn_cast<llvm::SwitchInst>(pred_term)) {
      std::vector<int64_t> switch_values;
      bool def_block = block == sw->getDefaultDest();

      for (llvm::SwitchInst::CaseHandle case_handle : sw->cases())
        if (def_block || case_handle.getCaseSuccessor() == block)
          switch_values.push_back(case_handle.getCaseValue()->getSExtValue());

      std::sort(switch_values.begin(), switch_values.end());
      for (int64_t val : switch_values)
        h = llvm::hash_combine(h, val);
    }
  }

  // Encode CFG information through terminators

  // Unconditional branch -> additional parameter, so that blocks and their
  // terminators have different hashes
  if (auto *uncond_br = dyn_cast<llvm::UncondBrInst>(term))
    h = llvm::hash_combine(h, 1);

  // Conditional branch COCKA2 TODO: lookup in the cache or LLVM's hash combine
  if (auto *cond_br = dyn_cast<llvm::CondBrInst>(term)) {
    // h = combine_hash(h, cache.lookup(cond_br->getCondition()));
    h = llvm::hash_combine(h, 2);
  }
  if (auto *sw = dyn_cast<llvm::SwitchInst>(term)) {
    h = llvm::hash_combine(h, 3);
  }

  // Return
  if (auto *ret = dyn_cast<llvm::ReturnInst>(term)) {
    h = llvm::hash_combine(h, 4);
    // h = combine_hash(h, cache.lookup(ret->getReturnValue()));
  }
  // COCKA2 TODO: other terminators
  return h;
}

static uint64_t compute_hash(
    const llvm::DenseMap<llvm::Value *, uint64_t> &cache,
    llvm::Region *region) {
  auto found = cache.find(region->getEntry());
  if (found != cache.end())
    return found->second;

  uint64_t h = compute_hash(cache, region->getEntry());
  h = combine_hash(
      h,
      region->isSubRegion() ? 2 : 1); // not zero to ensure regions and their
                                      // entry blocks have different hashes
  return h;
}

static uint64_t hash_type(llvm::Type *type) {
  if (type->isIntegerTy())
    return llvm::hash_combine(llvm::StringRef("int"),
                              type->getIntegerBitWidth());
  if (type->isFloatingPointTy())
    return llvm::hash_combine(llvm::StringRef("fp"), type->getTypeID());
  if (type->isPointerTy())
    return llvm::hash_combine(llvm::StringRef("ptr"));
  if (type->isArrayTy())
    return llvm::hash_combine(llvm::StringRef("array"),
                              type->getArrayNumElements(),
                              hash_type(type->getArrayElementType()));
  if (type->isStructTy()) {
    uint64_t h = llvm::hash_combine(llvm::StringRef("struct"),
                                    type->getStructNumElements());
    for (llvm::Type *elem : type->subtypes())
      h = llvm::hash_combine(h, hash_type(elem));
    return h;
  }
  if (auto *vec_type = dyn_cast<llvm::VectorType>(type)) {
    llvm::ElementCount elem_count = vec_type->getElementCount();
    return llvm::hash_combine(llvm::StringRef("vec"),
                              elem_count.getKnownMinValue(),
                              elem_count.isScalable(),
                              hash_type(vec_type->getElementType()));
  }
  return llvm::hash_combine(type->getTypeID());
}

static uint64_t hash_constant(llvm::Constant *constant) {
  if (auto *const_int = dyn_cast<llvm::ConstantInt>(constant))
    return llvm::hash_combine(const_int->getBitWidth(), const_int->getValue());

  if (auto *const_float = dyn_cast<llvm::ConstantFP>(constant))
    return llvm::hash_combine(const_float->getValueAPF().bitcastToAPInt());

  if (isa<llvm::ConstantPointerNull>(constant))
    return llvm::hash_combine(llvm::StringRef("null"),
                              constant->getType()->getTypeID());

  if (isa<llvm::UndefValue>(constant))
    return llvm::hash_combine(llvm::StringRef("undef"));

  // Unknown constant kind — hash by type structure
  // TODO: we may want to fall back on pointer hashing here.
  return hash_type(constant->getType());
}

static uint64_t hash_value(llvm::DenseMap<llvm::Value *, uint64_t> &cache,
                           llvm::DenseSet<llvm::Value *> &in_progress,
                           llvm::Value *value,
                           llvm::Region *region) {
  auto found = cache.find(value);
  if (found != cache.end())
    return found->second;

  // Cycle detected, return a stable placeholder until we can resolve it.
  if (in_progress.contains(value))
    return llvm::hash_combine(llvm::StringRef("cycle"),
                              hash_type(value->getType()));
  in_progress.insert(value);

  uint64_t h = 0;

  // Handle constants
  if (auto *constant = dyn_cast<llvm::Constant>(value)) {
    h = hash_constant(constant);
    if (auto *poison = dyn_cast<llvm::PoisonValue>(constant))
      h = llvm::hash_combine(h, llvm::StringRef("poison"));
    if (auto *undef = dyn_cast<llvm::UndefValue>(constant))
      h = llvm::hash_combine(h, llvm::StringRef("undef"));

  } else if (auto *arg = dyn_cast<llvm::Argument>(value)) {
    h = llvm::hash_combine(llvm::StringRef("arg"), arg->getArgNo());

  }
  // Handle constants
  else if (auto *inst = dyn_cast<llvm::Instruction>(value)) {
    h = llvm::hash_combine(inst->getOpcode(), inst->getType());
    // Encode type for memory instructions

    // Alloca
    if (auto *alloca = dyn_cast<llvm::AllocaInst>(inst))
      h = llvm::hash_combine(h, alloca->getAllocatedType());

    // Load
    if (auto *load = dyn_cast<llvm::LoadInst>(inst)) {
      h = llvm::hash_combine(h, load->getPointerOperandType());
      h = llvm::hash_combine(h, cache.lookup(load->getPointerOperand()));
    }

    // Store
    if (auto *store = dyn_cast<llvm::StoreInst>(inst)) {
      h = llvm::hash_combine(h, store->getPointerOperandType());
      h = llvm::hash_combine(h, cache.lookup(store->getPointerOperand()));
    }

    // COCKA2 TODO: other memory instructions

    if (auto *sw = dyn_cast<llvm::SwitchInst>(inst)) {
      h = llvm::hash_combine(h, sw->getNumCases());
      for (auto case_handle : sw->cases())
        h = llvm::hash_combine(h, case_handle.getCaseValue()->getSExtValue());
    }
    // COCKA2 TODO: other terminator instructions

    for (llvm::Value *op : inst->operands())
      h = llvm::hash_combine(h, hash_value(cache, in_progress, op, region));
  } else { // external value
    h = llvm::hash_combine(llvm::StringRef("extern"), value->getType());
  }

  in_progress.erase(value);
  cache[value] = h;

  return h;
}

static void hash_instructions(llvm::DenseMap<llvm::Value *, uint64_t> &cache,
                              llvm::Function *function,
                              llvm::RegionInfo *region_info) {

  llvm::DenseSet<llvm::Value *> in_progress;

  // Iterate over the function to hash values.
  llvm::ReversePostOrderTraversal<llvm::Function *> rpo_traversal(function);
  for (llvm::BasicBlock *block : rpo_traversal) {
    llvm::Region *region = region_info->getRegionFor(block);
    for (llvm::Instruction &inst : *block)
      hash_value(cache, in_progress, &inst, region);
  }

  return;
}

// ====---- GumNode ----==== //
GumNode::GumNode(llvm::Instruction *instr,
                 const llvm::DenseMap<llvm::Value *, uint64_t> &cache)
  : instr{ instr },
    block{ nullptr },
    label{ cache.lookup(instr) }, // COCKA2 TODO : is this correct?
    children{} {
  this->subtree_hash = this->label; // COCKA2 TODO:  WHY?
}

GumNode::GumNode(llvm::BasicBlock *block,
                 const llvm::DenseMap<llvm::Value *, uint64_t> &cache)
  : block{ block },
    label{ compute_hash(cache, block) },
    children{} {
  this->subtree_hash = this->label;
}

GumNode::GumNode(llvm::Region *region,
                 const llvm::DenseMap<llvm::Value *, uint64_t> &cache)
  : block{ region->getEntry() },
    region{ region },
    label{ compute_hash(cache, region) },
    children{} {
  this->subtree_hash = this->label;
}

llvm::SmallVector<GumNode *> GumNode::postorder() {
  llvm::SmallVector<GumNode *> result;

  // RPO traversal.
  llvm::SmallVector<GumNode *> stack;
  stack.push_back(this);

  while (not stack.empty()) {
    GumNode *node = stack.pop_back_val();
    result.push_back(node);

    for (GumNode *child : node->children)
      stack.push_back(child);
  }

  // Reverse to get the postorder.
  std::reverse(result.begin(), result.end());

  return result;
}

//@brief Value >= indicates the type, -1 indicates no type
int GumNode::get_type() {
  if (is_region)
    return 0;
  if (is_block)
    return 1;
  if (is_instr)
    return 2;
  // No type indicates a tree construction bug
  return -1;
}

llvm::Value *GumNode::get_value() {
  if (this->get_type() == 1) {
    NIFTY_ASSERT(this->block,
                 "BasicBlock GumNode does not have the block field defined\n");
    return this->block;
  }
  if (this->get_type() == 2) {
    NIFTY_ASSERT(this->instr,
                 "Instruction GumNode does not have the instr field defined\n");
    return this->instr;
  }
  NIFTY_ASSERT(
      false,
      "GumNode::get_value called on a GumNode which is not a basic block or an instruction!");
  return nullptr;
}
static bool nodes_match(GumNode *src, GumNode *tgt) {
  return src && tgt && src->match == tgt && tgt->match == src;
}

static llvm::raw_ostream &node_name(llvm::raw_ostream &os, GumNode *node) {
  // Is this a leaf (no children = plain BB) or an internal this (region)?
  os << "<" << node->idx << "> ";
  os << (node->instr ? "Instruction" : node->region ? "Region" : "Block");

  // BB name or number
  if (node->block) {
    os << "[";
    node->block->printAsOperand(os, false);
    os << "]";
  } else if (node->instr) {
    std::string i_string;
    llvm::raw_string_ostream i_stream(i_string);
    node->instr->print(i_stream);
    os << "[" << llvm::StringRef(i_string).ltrim() << "]";
  } else {
    os << "[?]";
  }

  return os;
}

static llvm::raw_ostream &print(llvm::raw_ostream &os,
                                GumNode *node,
                                unsigned indent = 0) {
  std::string pad(indent * 2, ' ');

  os << pad;

  node_name(os, node);

  // Label summary
  // os << " hash=" << llvm::format_hex(uint64_t(node->label), 10);

  // Structural

  // os << " height=" << node->height;
  // os << " subhash=" << llvm::format_hex(node->subtree_hash, 10);

  // Match status
  if (node->match) {
    if (node->dirty)
      os << " matched, dirty => ";
    else
      os << " matched, clean => ";
    node_name(os, node->match);
  } else {
    os << " unmatched, dirty";
  }

  os << "\n";

  // Recurse into children
  for (GumNode *child : node->children) {
    print(os, child, indent + 1);
  }

  return os;
}

llvm::raw_ostream &operator<<(llvm::raw_ostream &os, GumNode *node) {
  if (not node)
    return os << "NULL\n";
  return print(os, node);
}

// ====---- Initialization ----==== //

static GumNode *build_block(
    llvm::BasicBlock *block,
    const llvm::DenseMap<llvm::BasicBlock *, unsigned> &rpo_index,
    const llvm::DenseMap<llvm::Value *, uint64_t> &hashes,
    std::list<GumNode> *gumnodes,
    llvm::DenseMap<int, GumNode *> &node_ids,
    bool is_source) {

  // Create a new GumNode
  gumnodes->push_back(GumNode(block, hashes));
  GumNode *node = &gumnodes->back();
  // Assign an ID to the new GumNode
  node->idx = gumnodes->size();
  node_ids[node->idx] = node;

  node->is_block = true;
  node->is_source = is_source;
  // Build direct instruction children
  unsigned counter = 0;
  for (llvm::Instruction &instr : *block) {
    counter++;
    // Notes: rpo_index for instructions is not needed
    gumnodes->push_back(GumNode(&instr, hashes));
    GumNode *child = &gumnodes->back();
    child->idx = gumnodes->size();
    node_ids[child->idx] = child;
    child->is_instr = true;
    child->is_source = is_source;
    child->parent = node;
    node->children.push_back(child);

    // Computing the subtree hash
    node->subtree_hash = combine_hash(node->subtree_hash, child->label);
  }
  node->height = 1;
  return node;
}

static GumNode *build_region(
    llvm::Region *region,
    const llvm::DenseMap<llvm::BasicBlock *, unsigned> &rpo_index,
    const llvm::DenseMap<llvm::Value *, uint64_t> &hashes,
    std::list<GumNode> *gumnodes,
    llvm::DenseMap<int, GumNode *> &node_ids,
    bool is_source) {

  // Create a node for this region.
  gumnodes->push_back(GumNode(region, hashes));
  GumNode *node = &gumnodes->back();
  // Assign an ID to this region
  node->idx = gumnodes->size();
  node_ids[node->idx] = node;

  node->is_region = true;
  node->is_source = is_source;

  { // Build the children.

    // We will build the children first, and reorder them later.
    llvm::SmallVector<std::pair<GumNode *, unsigned>> ordered_children;

    // Build direct subregion children.
    for (std::unique_ptr<llvm::Region> &sub_region : *region) {
      unsigned index = rpo_index.lookup(sub_region->getEntry());
      GumNode *child = build_region(sub_region.get(),
                                    rpo_index,
                                    hashes,
                                    gumnodes,
                                    node_ids,
                                    is_source);
      child->parent = node;
      ordered_children.emplace_back(child, index);
    }

    // Build direct block children.
    llvm::RegionInfo *info = region->getRegionInfo();

    for (llvm::BasicBlock *block : llvm::breadth_first(region->getEntry())) {
      if (!region->contains(block))
        continue;
      // Skip subregion entry blocks.
      if (region->getSubRegionNode(block))
        continue;
      // Skip blocks that belong to any subregion other than this one.
      if (info->getRegionFor(block) != region)
        continue;

      unsigned index = rpo_index.lookup(block);
      GumNode *child =
          build_block(block, rpo_index, hashes, gumnodes, node_ids, is_source);
      child->parent = node;
      ordered_children.emplace_back(child, index);
    }

    // Sort the children by RPO index of their entry block.
    llvm::sort(ordered_children,
               [](auto &a, auto &b) { return a.second < b.second; });

    // Output the children in order.
    for (auto &[child, _index] : ordered_children)
      node->children.push_back(child);
  }

  { // Compute height and subtree hash bottom-up.
    if (node->children.empty()) {
      node->height = 0;
      node->subtree_hash = node->label;
    } else {
      node->height =
          1 + (*llvm::max_element(node->children, [](GumNode *a, GumNode *b) {
                return a->height < b->height;
              }))->height;
      uint64_t h = node->label;
      for (GumNode *child : node->children)
        h = h * 131 + child->subtree_hash; // TOREMOVE
      node->subtree_hash = h;
    }
  }

  return node;
}

GumNode *build_tree(llvm::Function *function,
                    llvm::RegionInfo *regions,
                    std::list<GumNode> *gumnodes,
                    llvm::DenseMap<int, GumNode *> &node_ids,
                    bool is_source) {
  // debugln("==== Build Tree ====");

  // debugln("---- Hash Instructions ----");
  llvm::DenseMap<llvm::Value *, uint64_t> inst_hashes;
  hash_instructions(inst_hashes, function, regions);

  // debugln("---- Compute Reverse Post-Order ----");
  llvm::ReversePostOrderTraversal<llvm::Function *> rpo_traversal(function);

  // debugln(" COCKA2 TODO---- Generate Branching Assumptions ----");

  llvm::DenseMap<llvm::BasicBlock *, unsigned> rpo_index;
  for (auto [index, block] : llvm::enumerate(rpo_traversal))
    rpo_index[block] = index;

  return build_region(regions->getTopLevelRegion(),
                      rpo_index,
                      inst_hashes,
                      gumnodes,
                      node_ids,
                      is_source);
}

// ====---- GumTree Top-down ----==== //
static void match_subtree(GumNode *src, GumNode *dst, GumMatches &matches) {
  NIFTY_ASSERT(src->subtree_hash == dst->subtree_hash,
               "Mismatched subtree hash!");

  // Record gumnode and value matches.
  matches[src] = dst;
  matches[dst] = src;

  // Record the match in the nodes.
  NIFTY_ASSERT(!dst->match, "Change of matching in match_subtree\n");
  dst->match = src;
  NIFTY_ASSERT(!src->match, "Change of matching in match_subtree\n");
  src->match = dst;

  // Recurse on children.
  for (auto [sc, dc] : llvm::zip(src->children, dst->children))
    match_subtree(sc, dc, matches);
}

static GumNode *prev_sibling(GumNode *node) {
  if (not node->parent)
    return nullptr;
  auto &siblings = node->parent->children;
  auto it = llvm::find(siblings, node);
  if (it == siblings.begin())
    return nullptr;
  return *std::prev(it);
}
static double ancestor_dice(GumNode *src, GumNode *can, GumMatches &matches) {
  unsigned matched = 0, total = 0;
  GumNode *s = src->parent;
  GumNode *c = can->parent;

  llvm::DenseSet<GumNode *> src_matches, dst_anc;
  // Collecting matches of src node ancestors
  while (s) {
    if (s->match)
      src_matches.insert(s->match);
    // auto it = matches.find(s);
    // if (it != matches.end()) {
    //   src_matches.insert(it->second);
    // }
    s = s->parent;
  }
  // Collecting dst node ancestors
  while (c) {
    dst_anc.insert(c);
    c = c->parent;
  }

  // Using Jaccard index = intersection / union
  llvm::DenseSet<GumNode *> in, un;
  in = llvm::set_intersection(src_matches, dst_anc);

  un = src_matches;

  llvm::set_union(un, dst_anc);

  unsigned in_size = in.size(), un_size = un.size();

  if (!un_size)
    return 0.0;
  return (double)in_size / un_size;

  while (s and c) {
    auto it = matches.find(s);
    if (it != matches.end() and it->second == c)
      ++matched;
    ++total;

    s = s->parent;
    c = c->parent;
  }
  if (total == 0)
    return 0.0;

  return double(matched) / total;
}

static GumNode *best_candidate(GumNode *src,
                               llvm::SmallVector<GumNode *> &candidates,
                               GumMatches &matches) {
  GumNode *best = nullptr;
  double best_score = -1.0;

  for (GumNode *can : candidates) {
    double score = 0.0;

    // Signal 1: parent is already matched to src's parent
    // This is the strongest signal, same position in tree
    if (src->parent and can->parent) {
      auto it = matches.find(src->parent);
      if (it != matches.end() and it->second == can->parent)
        score += 2.0;
    }

    // Signal 2: left sibling is already matched to src's left sibling
    // Gives positional ordering within a parent's children
    GumNode *src_prev_sibling = prev_sibling(src),
            *can_prev_sibling = prev_sibling(can);
    if (src_prev_sibling and can_prev_sibling) {
      auto it = matches.find(src_prev_sibling);
      if (it != matches.end() and it->second == can_prev_sibling)
        score += 1.0;
    }

    // Signal 3: dice similarity of already-matched ancestors
    // Handles the case where neither parent nor sibling is matched yet

    score += 0.5 * ancestor_dice(src, can, matches);

    // More granular scoring for terminator instructions as of now, COCKA2 TODO:
    // extend to non-terminator instructions, regions and blocks

    if (src->instr && can->instr) {
      llvm::Instruction *s = src->instr, *c = can->instr;
      unsigned s_code = s->getOpcode(), c_code = c->getOpcode();
      double instr_score = 0.5;
      // For all instructions

      // Instruction type 1 : Terminators
      if (s->isTerminator()) {
        switch (s_code) {
          case llvm::Instruction::UncondBr:
            // COCKA2 TODO:See if the hashes of the blocks they are branching to
            // are the same

            // Compare syntactic equality of blocks being branched on
            {
              llvm::BasicBlock *s_br_block = s->getSuccessor(0),
                               *c_br_block = c->getSuccessor(0);
              if (s_br_block->hasName() && c_br_block->hasName()
                  && s_br_block->getName().equals_insensitive(
                      c_br_block->getName()))
                score += instr_score;

              instr_score /= 2;
            }

            break;
          case llvm::Instruction::CondBr: {
            llvm::CondBrInst *s_cast = llvm::dyn_cast<llvm::CondBrInst>(s);
            llvm::CondBrInst *c_cast = llvm::dyn_cast<llvm::CondBrInst>(c);
            llvm::Value *s_cond = s_cast->getCondition(),
                        *c_cond = c_cast->getCondition();
            if (s_cond->hasName() && c_cond->hasName()
                && !s_cond->getName().compare(c_cond->getName()))
              score += instr_score;
            instr_score /= 2;
            // Blocks branched to are syntactically equal
            llvm::BasicBlock *s_block_1 = s_cast->getSuccessor(0),
                             *s_block_2 = s_cast->getSuccessor(1),
                             *c_block_1 = c_cast->getSuccessor(0),
                             *c_block_2 = c_cast->getSuccessor(1);

            // First src block == first can block, and vice versa

            if (s_block_1->hasName() && c_block_1->hasName()
                && s_block_1->getName().equals_insensitive(
                    c_block_1->getName()))
              score += instr_score / 2.0;
            if (s_block_2->hasName() && c_block_2->hasName()
                && s_block_2->getName().equals_insensitive(
                    c_block_2->getName()))
              score += instr_score / 2.0;
            instr_score /= 2;

            // First src block == second can block, and vice versa
            if (s_block_1->hasName() && c_block_2->hasName()
                && s_block_1->getName().equals_insensitive(
                    c_block_2->getName()))
              score += instr_score / 2.0;
            if (s_block_2->hasName() && c_block_1->hasName()
                && s_block_2->getName().equals_insensitive(
                    c_block_1->getName()))
              score += instr_score / 2.0;
            instr_score /= 2;

          } break;
          case llvm::Instruction::Ret:
            std::cout << s->getOpcodeName()
                      << " instruction is not handled in best_candidate\n";
            break;
          default:
            std::cout << s->getOpcodeName()
                      << " instruction is not handled in best_candidate\n";
            break;
        }
      }
    }
    if (score > best_score) {
      best_score = score;
      best = can;
    }
  }

  // If candidate had a positive score, return it.
  if (best_score > 0.0)
    return best;

  // Otherwise, return NULL to try smaller subtrees.
  return nullptr;
}

static void top_down(GumNode *src, GumNode *dst, GumMatches &matches) {
  // debugln("==== Top-Down ====");

  // Max-priority queue ordered by node height
  // Each entry is a list of nodes at that height
  // NOTE: This function assumes that iterators are stable under erasure.
  using MaxPrioQueue =
      std::map<unsigned, llvm::SmallVector<GumNode *>, std::greater<unsigned>>;
  MaxPrioQueue src_queue, dst_queue;

  // Helper function to push node at its height.
  auto push_open = [](GumNode *n, MaxPrioQueue &q) {
    q[n->height].push_back(n);
  };

  push_open(src, src_queue);
  push_open(dst, dst_queue);

  while (not src_queue.empty() and not dst_queue.empty()) {
    auto src_begin = src_queue.begin(), dst_begin = dst_queue.begin();
    unsigned src_max = src_begin->first, dst_max = dst_begin->first;

    // debugln("src.max = ", src_max, "    dst.max = ", dst_max);

    // Always process the taller side down to match heights.
    if (src_max != dst_max) {
      auto &taller = src_max > dst_max ? src_queue : dst_queue;
      for (auto *n : taller.begin()->second)
        for (auto *c : n->children)
          push_open(c, taller);
      taller.erase(taller.begin());
      continue;
    }

    // Fetch the nodes at the shared height.
    auto &src_nodes = src_begin->second, &dst_nodes = dst_begin->second;

    // debugln("# SRC NODES ", src_nodes.size());
    // debugln("# DST NODES ", dst_nodes.size());

    // Group dst nodes by subtree hash for fast lookup.
    llvm::DenseMap<uint64_t, llvm::SmallVector<GumNode *>> dst_by_subtree_hash,
        dst_by_hash;
    for (GumNode *n : dst_nodes) {
      dst_by_subtree_hash[n->subtree_hash].push_back(n);
      dst_by_hash[n->label].push_back(n);
    }

    // Heights are equal, try to match by subtree hash.

    for (GumNode *s : src_nodes) {
      // Skip if matched in the previous top-down phase by subtree hashes
      if (s->match && s->match->subtree_hash == s->subtree_hash) {
        for (auto *c : s->children)
          push_open(c, src_queue);
        continue;
      }
      bool subtree_matching = false;
      auto it = dst_by_subtree_hash.find(s->subtree_hash);
      if (it != dst_by_subtree_hash.end())
        subtree_matching = true;
      if (subtree_matching) {

        auto &candidates = it->second;

        // Filtering out matched candidates
        auto filter = [matches](GumNode *cons) {
          return !matches.contains(cons);
        };
        candidates = llvm::filter_to_vector(candidates, filter);
        // Unique match at this height, commit entire isomorphic subtree.
        if (candidates.size() == 1) {
          GumNode *candidate = candidates.front();
          match_subtree(s, candidate, matches);
          continue;
        }

        // Ambiguous, find best candidate by position similarity.

        GumNode *best = best_candidate(s, candidates, matches);
        if (best) {
          match_subtree(s, best, matches);
          continue;
        }
      }
      // No candidate -> match based on labels (local hash information) instead
      // of subtree-hashing

      it = dst_by_hash.find(s->label);
      if (it == dst_by_hash.end()) {
        // No match at this height, push children to try smaller subtrees.
        for (auto *c : s->children)
          push_open(c, src_queue);
        continue;
      }

      auto &candidates = it->second;
      // Filtering out matched candidates
      auto filter = [matches](GumNode *cons) {
        return !matches.contains(cons);
      };
      candidates = llvm::filter_to_vector(candidates, filter);
      // Unique match at this height, commit entire isomorphic subtree.
      if (candidates.size() == 1) {
        GumNode *candidate = candidates.front();
        matches[s] = candidate;
        matches[candidate] = s;
        s->match = candidate;
        candidate->match = s;
      }

      // Ambiguous, find best candidate by position similarity.

      auto *best = best_candidate(s, candidates, matches);
      if (best) {
        matches[s] = best;
        matches[best] = s;
        s->match = best;
        best->match = s;
      }
      // Push children to try smaller subtrees.
      for (auto *c : s->children)
        push_open(c, src_queue);
    }

    // Dst unmatched => push its children
    for (GumNode *d : dst_nodes) {
      // Not matched or matched during the bottom-up phase instead of top-down
      if (not d->match || (d->match->subtree_hash != d->subtree_hash))
        for (GumNode *c : d->children)
          push_open(c, dst_queue);
    }

    // Dequeue this height.
    src_queue.erase(src_begin);
    dst_queue.erase(dst_begin);
  }
}

// ====---- GumTree Bottom-up ----===== //
static void _descendants(llvm::SmallVector<GumNode *> &result, GumNode *node) {
  for (GumNode *child : node->children) {
    result.push_back(child);
    _descendants(result, child);
  }
}

static llvm::SmallVector<GumNode *> descendants(GumNode *node) {
  llvm::SmallVector<GumNode *> result;
  _descendants(result, node);
  return result;
}

static bool is_descendant(GumNode *node, GumNode *root) {
  GumNode *cur = node->parent;
  while (cur) {
    if (cur == root)
      return true;
    cur = cur->parent;
  }
  return false;
}

static double dice(GumNode *src, GumNode *dst, const GumMatches &matches) {
  llvm::SmallVector<GumNode *> src_descendants = descendants(src),
                               dst_descendants = descendants(dst);

  unsigned total = src_descendants.size() + dst_descendants.size();
  if (total == 0)
    return 0.0;

  unsigned common = 0;
  for (auto *desc : src_descendants) {
    auto it = matches.find(desc);
    if (it != matches.end())
      if (is_descendant(it->second, dst))
        ++common;
  }
  return 2.0 * common / total;
}

static void bottom_up(GumNode *src,
                      GumNode *dst,
                      GumMatches &matches,
                      bool refine_top_down = false,
                      double dice_threshold = 0.5) {
  // debugln("==== Bottom-Up ====");

  for (GumNode *s : src->postorder()) {
    // Already matched.
    if (s->match)
      continue;

    bool s_is_leaf = s->children.empty();

    // Find best candidate in dst by dice similarity.
    GumNode *best = nullptr;
    double best_dice = 0.0;

    for (GumNode *d : dst->postorder()) {
      // Already matched.
      if (d->match)
        continue;
      // Local information does not match.
      double d_dice = 0.0;
      // Internal nodes match on dice threshold.
      d_dice = dice(s, d, matches);
      if (d_dice >= dice_threshold and d_dice > best_dice) {
        best_dice = d_dice;
        best = d;
      }
    }

    if (best) {
      matches[s] = best;
      matches[best] = s;
      best->match = s;
      s->match = best;

      // Optionally, recover any missed subtree matches.
      if (refine_top_down)
        top_down(s, best, matches);
    }
  }
}

static void match_instructions(GumNode *src, GumMatches &matches) {
  // Instruction
  if (src->is_instr)
    return;

  if (!src->is_block) {
    if (src->is_region) {
      for (GumNode *child : src->children)
        match_instructions(child, matches);
      // Neither a block nor a region, must be an instruction, thus returned
      // previously
    }
    return;
  }

  // Block
  if (!src->match)
    return;

  GumNode *match = src->match;
  // COCKA2 TODO: as of now only match instructions in case their count is the
  // same

  if (src->block->size() != match->block->size())
    return;
  for (llvm::SmallVector<GumNode *>::iterator
           src_it = src->children.begin(),
           match_it = match->children.begin(),
           src_end = src->children.end();
       src_it != src_end;
       src_it++, match_it++) {
    GumNode *src_node = *src_it, *match_node = *match_it;
    llvm::Instruction *src_instr = src_node->instr,
                      *match_instr = match_node->instr;
    if (src_instr->getOpcode() == match_instr->getOpcode()) {
      matches[src_node] = match_node;
      matches[match_node] = src_node;
      src_node->match = match_node;
      match_node->match = src_node;
    }
  }
}

// ====---- GumTree ----==== //
GumTree::GumTree(llvm::Function *src,
                 llvm::Function *dst,
                 llvm::RegionInfo *src_regions,
                 llvm::RegionInfo *dst_regions,
                 bool refine_top_down,
                 double match_threshold,
                 DiffStats *diff_stats,
                 std::list<GumNode> *gumnodes)
  : matches{},
    gumnodes(gumnodes) {
  // To prevent any redeclaration/no declaration errors
  auto start = high_resolution_clock::now();
  auto end = high_resolution_clock::now();
  double duration = 0.0;
  // Build GumTree.
  start = high_resolution_clock::now();
  { this->src = build_tree(src, src_regions, gumnodes, node_ids, true); }
  end = high_resolution_clock::now();
  duration = duration_cast<microseconds>(end - start).count() / 1000000.0;
  diff_stats->build_tree_src_duration = duration;
  diff_stats->src_tree_height = this->src->height;

  start = high_resolution_clock::now();
  { this->dst = build_tree(dst, dst_regions, gumnodes, node_ids, false); }
  end = high_resolution_clock::now();
  duration = duration_cast<microseconds>(end - start).count() / 1000000.0;
  diff_stats->build_tree_tgt_duration = duration;
  diff_stats->tgt_tree_height = this->dst->height;

  diff_stats->build_tree_duration =
      diff_stats->build_tree_src_duration + diff_stats->build_tree_tgt_duration;

  // Match GumTree.

  start = high_resolution_clock::now();

  { top_down(this->src, this->dst, this->matches); }

  end = high_resolution_clock::now();
  duration = duration_cast<microseconds>(end - start).count() / 1000000.0;
  diff_stats->top_down_duration = duration;
  start = high_resolution_clock::now();

  { // COCKA2 TODO: also  measures calling refine_top_down, that one must be
    // separate
    bottom_up(this->src,
              this->dst,
              this->matches,
              refine_top_down,
              match_threshold);
  }
  end = high_resolution_clock::now();

  duration = duration_cast<microseconds>(end - start).count() / 1000000.0;

  diff_stats->bottom_up_duration = duration;
  if (!refine_top_down)
    diff_stats->refine_top_down_duration = 0.0;
  // COCKA2 TODO: record the time taken in perf
  match_instructions(this->src, this->matches);

  diff_stats->gum_tree_duration = diff_stats->top_down_duration
                                  + diff_stats->bottom_up_duration
                                  + diff_stats->refine_top_down_duration;
}

// Copy constructor
GumTree::GumTree(GumTree *tree) {
  src = tree->src;
  dst = tree->dst;
  matches = tree->matches;
  is_dirty = tree->is_dirty;
  gumnodes = tree->gumnodes;
  // TODO: this should not be a copy operation, which it is right now
  node_ids = tree->node_ids;
}

/** GumTree Helper functions */
bool GumTree::is_valid_id(int id) {
  return node_ids.contains(id);
}

GumNode *GumTree::get_match_or_null(int id) {
  if (is_valid_id(id) && id_matches.contains(id) && is_valid_id(id_matches[id]))
    return node_ids[id_matches[id]];
  return NULL;
}

GumNode *GumTree::get_match_or_null(GumNode *node) {
  NIFTY_ASSERT(node, std::string("NULL GumNode passed to ") + __FUNCTION__);
  return get_match_or_null(node->idx);
}

//@brief Save matching and dirty data into tree containers (matches and
// is_dirty)
void GumTree::save_matching() {
  save_matching_node(src);
  save_matching_node(dst);
}

void GumTree::save_matching_node(GumNode *node) {
  NIFTY_ASSERT(node,
               std::string("GumNode passed to ") + __FUNCTION__ + " is NULL\n");

  if (node->match) {
    matches[node] = node->match;
    id_matches[node->idx] = node->match->idx;
  }
  if (node->dirty && node->is_source)
    is_dirty.insert(node->idx);

  for (GumNode *child : node->children)
    save_matching_node(child);
}

GumNode *GumTree::compute_lca(llvm::DenseSet<int> &is_dirty) {
  // Walk each dirty node up to the root.
  llvm::DenseMap<int, unsigned> ancestor_count;
  for (int id : is_dirty) {
    GumNode *current = node_ids[id];
    while (current) {
      ++ancestor_count[current->idx];
      current = current->parent;
    }
  }
  GumNode *src_root = this->src;
  GumNode *lca = this->src;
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

// TODO: only recomputing for instructions. Do also for blocks
void GumTree::recompute_dirty(GumNode *node,
                              llvm::StringMap<std::string> &local_matches) {
  if (node->is_instr)
    recompute_dirty_instr(node, local_matches);
  else
    for (GumNode *child : node->children)
      recompute_dirty(child, local_matches);
}
void GumTree::recompute_dirty_instr(
    GumNode *node,
    llvm::StringMap<std::string> &local_matches) {

  if (id_matches.count(node->idx)) {
    node->dirty = true;
    is_dirty.insert(node->idx);
    return;
  }
  if (!is_clean_instr(node, local_matches)) {
    node->dirty = true;
    is_dirty.insert(node->idx);
  } else {
    node->dirty = false;
    is_dirty.erase(node->idx);
  }
}

bool GumTree::is_clean_instr(GumNode *node,
                             llvm::StringMap<std::string> &local_matches) {
  llvm::Instruction *src_instr = node->instr,
                    *tgt_instr = get_match_or_null(node)->instr;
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
    return is_clean_phi(src_instr, tgt_instr, local_matches);
  if (auto *src_sw = llvm::dyn_cast<llvm::SwitchInst>(src_instr))
    return is_clean_switch(src_instr, tgt_instr, local_matches);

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
      if (!local_matches.count(src_name))
        return false;
      std::string tgt_name = local_matches.lookup(src_name);
      map.emplace_back(i, tgt_name);
      rev_map.emplace_back(i, src_name);
    }

    // Function call argument
    if (auto *src_arg = llvm::dyn_cast<llvm::Argument>(src_op)) {
      std::string src_name = src_arg->getNameOrAsOperand();
      if (!local_matches.count(src_name))
        return false;
      std::string tgt_name = local_matches.lookup(src_name);
      map.emplace_back(i, tgt_name);
      rev_map.emplace_back(i, src_name);
    }

    // Basic Block
    if (auto *src_bb = llvm::dyn_cast<llvm::BasicBlock>(src_op)) {
      std::string src_name = src_bb->getNameOrAsOperand();
      if (!local_matches.count(src_name))
        return false;
      std::string tgt_name = local_matches.lookup(src_name);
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

bool GumTree::is_clean_phi(llvm::Instruction *src_instr,
                           llvm::Instruction *tgt_instr,
                           llvm::StringMap<std::string> &local_matches) {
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
      if (!local_matches.count(src_name))
        return false;
      std::string tgt_name = local_matches.lookup(src_name);
      value_map.emplace_back(i, tgt_name);
      rev_value_map.emplace_back(i, src_name);
    }

    // Function call argument
    if (auto *src_arg = llvm::dyn_cast<llvm::Argument>(src_val)) {
      std::string src_name = src_arg->getNameOrAsOperand();
      if (!local_matches.count(src_name))
        return false;
      std::string tgt_name = local_matches.lookup(src_name);
      value_map.emplace_back(i, tgt_name);
      rev_value_map.emplace_back(i, src_name);
    }

    // Unlike the value, basic block must always be renamed
    std::string src_bb_name = src_bb->getNameOrAsOperand();
    if (!local_matches.count(src_bb_name))
      return false;
    std::string tgt_bb_name = local_matches.lookup(src_bb_name);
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
bool GumTree::is_clean_switch(llvm::Instruction *src_instr,
                              llvm::Instruction *tgt_instr,
                              llvm::StringMap<std::string> &local_matches) {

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
    if (!local_matches.count(src_bb_name))
      return false;
    std::string tgt_bb_name = local_matches.lookup(src_bb_name);
    bb_map.push_back(tgt_bb_name);
    rev_bb_map.push_back(src_bb_name);
  }

  // Condition variable
  std::string src_cond_name, tgt_cond_name;
  llvm::Value *src_cond = src_sw->getCondition();

  // Local variable
  if (auto *src_iv = llvm::dyn_cast<llvm::Instruction>(src_cond)) {
    src_cond_name = src_iv->getNameOrAsOperand();
    if (!local_matches.count(src_cond_name))
      return false;
    tgt_cond_name = local_matches.lookup(src_cond_name);
    src_iv->setName(tgt_cond_name);
  }

  // Function call argument
  if (auto *src_arg = llvm::dyn_cast<llvm::Argument>(src_cond)) {
    src_cond_name = src_arg->getNameOrAsOperand();
    if (!local_matches.count(src_cond_name))
      return false;
    tgt_cond_name = local_matches.lookup(src_cond_name);
    src_arg->setName(tgt_cond_name);
  }

  // Default BB
  std::string src_def_name = src_sw->getDefaultDest()->getNameOrAsOperand();
  if (!local_matches.count(src_def_name))
    return false;
  std::string tgt_def_name = local_matches.lookup(src_def_name);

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
