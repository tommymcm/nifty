#ifndef NIFTY_GUMTREE_H
#define NIFTY_GUMTREE_H

#include <llvm/Analysis/RegionInfo.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/Instruction.h>

#include "rapidjson/document.h"

#include "nifty/diff.hh"
#include "nifty/perf.hh"
namespace nifty {

struct GumNode {
  /** Entry block for the region, null for an instruction */
  llvm::BasicBlock *block = nullptr;
  /** Region (or null, if this is a leaf)*/
  llvm::Region *region = nullptr;
  /** Instruction (null otherwise) */
  llvm::Instruction *instr = nullptr;
  /** Is this a region, block, or an instruction */
  bool is_region = false, is_block = false, is_instr = false;
  /** Block hash */
  uint64_t label;
  /** Combined block hashes of children */
  uint64_t subtree_hash;
  /** Height in tree */
  unsigned height = 0;
  /** Postorder traversal index, for ordering during matching*/
  int postorder_index = 0;

  /** Direct parent region, NULL if root */
  GumNode *parent = nullptr;
  /** Direct children of this region node */
  llvm::SmallVector<GumNode *> children;

  // Matching state
  GumNode *match = nullptr;

  // Whether marked as dirty
  bool dirty = false;

  // Global ID
  int idx = -1;

  // Is it in SRC or DST GumTree
  bool is_source = true;

  /** Construct a node for the instruction */
  GumNode(llvm::Instruction *instr,
          const llvm::DenseMap<llvm::Value *, uint64_t> &cache);
  /** Construct a node for the basic block */
  GumNode(llvm::BasicBlock *block,
          const llvm::DenseMap<llvm::Value *, uint64_t> &cache);
  /** Construct a node for the region */
  GumNode(llvm::Region *region,
          const llvm::DenseMap<llvm::Value *, uint64_t> &cache);

  /** Fetch a postorder traversal of the node */
  llvm::SmallVector<GumNode *> postorder();

  int get_type();
  llvm::Value *get_value();
  /** Do GumNodes match to each other */
  static bool nodes_match(GumNode *src, GumNode *tgt);

  friend llvm::raw_ostream &operator<<(llvm::raw_ostream &, GumNode *);
};

/** Mapping between matched GumTree nodes */
using GumMatches = typename llvm::DenseMap<GumNode *, GumNode *>;

struct GumTree {
  /** Tree roots */
  GumNode *src, *dst;
  /** Matched nodes and the respective values */
  GumMatches matches;
  /** GumNode matchings (ID to ID) */
  llvm::DenseMap<int, int> id_matches;
  /** Whether GumNodes are clean or dirty */
  llvm::DenseSet<int> is_dirty;
  /** IDs of GumNodes (the reverse mapping is stored in GumNodes themselves) */
  llvm::DenseMap<int, GumNode *> node_ids;

  /** Stable container for GumNodes */
  std::list<GumNode> *gumnodes;

  /** Construct a GumTree by diff'ing the two functions */
  GumTree(llvm::Function *src,
          llvm::Function *dst,
          llvm::RegionInfo *src_regions,
          llvm::RegionInfo *dst_regions,
          bool refine_top_down = false,
          double match_threshold = 0.5,
          DiffStats *diff_stats = new DiffStats(),
          std::list<GumNode> *gumnodes = {});
  /** Copy constructor */
  GumTree(GumTree *tree);

  /** Helper functions */
  bool is_valid_id(int id);
  GumNode *get_match_or_null(int id);
  GumNode *get_match_or_null(GumNode *node);

  /** Save the matching and dirty info from GumNodes into matches and is_dirty
   */
  void save_matching();
  void save_matching_node(GumNode *node);
  void recompute_dirty(GumNode *node,
                       llvm::StringMap<std::string> &local_matches);
  void recompute_dirty_instr(GumNode *node,
                             llvm::StringMap<std::string> &local_matches);
  bool is_clean_instr(GumNode *node,
                      llvm::StringMap<std::string> &local_matches);
  bool is_clean_phi(llvm::Instruction *src_instr,
                    llvm::Instruction *tgt_instr,
                    llvm::StringMap<std::string> &local_matches);
  bool is_clean_switch(llvm::Instruction *src_instr,
                       llvm::Instruction *tgt_instr,
                       llvm::StringMap<std::string> &local_matches);
  GumNode *compute_lca(llvm::DenseSet<int> &is_dirty);
};
void get_instruction_gumnodes(llvm::DenseSet<GumNode *> *nodes, GumNode *node);

} // namespace nifty

#endif // NIFTY_GUMTREE_H
