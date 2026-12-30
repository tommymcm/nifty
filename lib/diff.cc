#include <llvm/Analysis/RegionInfo.h>

#include "nifty/assert.hh"
#include "nifty/checker.hh"
#include "nifty/constraints.hh"
#include "nifty/diff.hh"
#include "nifty/extract.hh"
#include "nifty/gumtree.hh"
#include "nifty/prompt.hh"
#include "nifty/regions.hh"

#include <chrono>
#include <iostream>

// MACROS
#define clock_now() high_resolution_clock::now()
#define compute_duration()                                                     \
  duration_cast<microseconds>(end - start).count() / 1000000.0

using namespace std::chrono;

namespace nifty {

static void collect_dirty_src(llvm::SmallVector<GumNode *> &dirty,
                              GumNode *node) {
  // Prevent duplicates in the vector
  if (!node->dirty) {
    if (not node->match) {
      // unmatched => added or removed
      dirty.push_back(node);

      node->dirty = true;

      // The parent MUST be dirty
      if (node->parent && !node->parent->dirty) {
        dirty.push_back(node->parent);
        node->parent->dirty = true;
        if (node->parent->match)
          node->parent->match->dirty = true;
      }
    } else {
      // matched, but different hash => modified.
      if (node->label != node->match->label) {
        dirty.push_back(node);
        node->dirty = true;
        node->match->dirty = true;
      }
      // matched, but has been moved => modified.
      // COCKA2 TODO: potentially unmatch
      if (node->parent && node->parent->match != node->match->parent) {
        dirty.push_back(node);
        node->dirty = true;
        node->match->dirty = true;
      }
      if (!node->parent && node->match->parent) {
        dirty.push_back(node);
        node->dirty = true;
        node->match->dirty = true;
      }
    }
  }

  // Recurse on children.
  for (GumNode *child : node->children)
    collect_dirty_src(dirty, child);
}

static void collect_dirty_dst(llvm::SmallVector<GumNode *> &dirty,
                              GumNode *node) {
  // Found an unmatched node.
  if (not node->match) {
    node->dirty = true;

    // Walk up to find the lowest matched ancestor in dst, then use its src
    // match as the dirty anchor.
    GumNode *current = node->parent;
    while (current and not current->match) {
      current->dirty = true;
      current = current->parent;
    }

    if (current && !current->match->dirty) {
      dirty.push_back(current->match);
      current->match->dirty = true;
    }
  } else {
    if (node->label != node->match->label) {
      node->dirty = true;
      // Redundant check: the  matched node must be dirty
      if (!node->match->dirty) {
        node->match->dirty = true;
        dirty.push_back(node->match);
      }
    }
    // matched, but in different blocks => modified.
    if (node->parent && node->parent->match != node->match->parent) {
      node->match->dirty = true;
      dirty.push_back(node->match);
    }
  }

  // Recurse on children.
  for (GumNode *child : node->children)
    collect_dirty_dst(dirty, child);
}

static llvm::SmallVector<GumNode *> collect_dirty(GumNode *src, GumNode *dst) {
  llvm::SmallVector<GumNode *> dirty;

  collect_dirty_src(dirty, src);
  collect_dirty_dst(dirty, dst);

  return dirty;
}

static GumNode *find_lca(GumNode *src_root,
                        const llvm::DenseSet<GumNode *> &dirty) {
  // Walk each dirty node up to the root.
  llvm::DenseMap<GumNode *, unsigned> ancestor_count;
  for (GumNode *node : dirty) {
    GumNode *current = node;
    while (current) {
      ++ancestor_count[current];
      current = current->parent;
    }
  }

  // The lowest common ancestor is the lowest node whose count equals
  // dirty.size(), i.e., all dirty paths pass through it.
  GumNode *lca = src_root;
  for (GumNode *n : src_root->postorder()) {
    if (ancestor_count[n] == dirty.size()) {
      lca = n;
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

static void subtree_sizes(GumNode *src_root,
                          llvm::DenseMap<GumNode *, unsigned> *size) {
  unsigned s = 1;
  for (GumNode *n : src_root->children) {
    subtree_sizes(n, size);
    s += (*size)[n];
  }
  (*size)[src_root] = s;
  return;
}

static void dirty_subtree_sizes(GumNode *src_root,
                                llvm::DenseMap<GumNode *, unsigned> *size,
                                const llvm::SmallVector<GumNode *> &dirty) {
  for (GumNode *node : dirty) {
    GumNode *current = node;
    while (current) {
      ++((*size)[current]);
      current = current->parent;
    }
  }
  return;
}
// INDEPENDENT EXTRACTION
static llvm::Function *extract_node(GumNode *node,
                                    const ExtractOptions &options) {
  if (llvm::Region *region = node->region)
    return extract(region, options);
  if (!node->is_block)
    std::cerr << "Passed node is not a block\n";

  return extract({ node->block }, options);
}

// @brief Assumes both are of the same GumNode type
// @brief As of now is very simple, values are matched if their instructions are
// matched. The return values are also matched
void match_values(GumNode *src,
                  GumNode *tgt,
                  llvm::DenseMap<llvm::Value *, llvm::Value *> *vmatch) {
  // Get all instructions as GumNodes
  llvm::DenseSet<GumNode *> instr_nodes(0);
  get_instruction_gumnodes(&instr_nodes, src);

  for (GumNode *instr_node : instr_nodes) {
    if (!instr_node->instr->isTerminator() && instr_node->match)
      (*vmatch)[instr_node->instr] = instr_node->match->instr;
  }
  return;
}

static std::pair<llvm::Function *, llvm::Function *> extract_node(
    GumNode *src,
    GumNode *tgt,
    llvm::DenseMap<llvm::Value *, llvm::Value *> *vmatchings,
    const ExtractOptions &options) {
  // Both must be of the same type of GumNode
  bool are_regions = src->is_region && tgt->is_region,
       are_blocks = src->is_block && tgt->is_block,
       are_instrs = src->is_instr && tgt->is_instr;
  NIFTY_ASSERT((are_regions + are_blocks + are_instrs) == 1,
               "SRC and TGT nodes do not have the same GumNode type");
  if (are_instrs)
    std::cerr
        << "Passed nodes are instructions; instruction extraction is not implemented yet ";
  if (are_regions)
    return extract(src->region, tgt->region, vmatchings, options);
  return extract({ src->block }, { tgt->block }, vmatchings, options);
}

static bool same_signature(llvm::Function *src, llvm::Function *dst) {
  // Check that they have the same function type.
  if (src->getType() != dst->getType())
    return false;

  // Check that they have the same calling convention.
  if (src->getCallingConv() != dst->getCallingConv())
    return false;

  // Check that they have the same attributes.
  if (src->getAttributes() != dst->getAttributes())
    return false;

  return true;
}

static unsigned rename_value(llvm::Value &val, unsigned counter) {
  std::string new_name = std::string("$") + std::to_string(counter);
  bool rename = false;
  if (auto *v = llvm::dyn_cast<llvm::Argument>(&val))
    rename = true;
  if (auto *v = llvm::dyn_cast<llvm::Instruction>(&val))
    if (!v->getType()->isVoidTy())
      rename = true;
  if (auto *v = llvm::dyn_cast<llvm::BasicBlock>(&val))
    rename = true;
  if (rename) {
    val.setName(new_name);
    counter++;
  }
  return counter;
}
static unsigned rename_values_bb(llvm::BasicBlock &bb, unsigned counter) {
  counter = rename_value(bb, counter);
  for (llvm::Instruction &instr : bb)
    counter = rename_value(instr, counter);

  return counter;
}
static void rename_values_func(llvm::Function *fun) {
  unsigned counter = 0;
  for (llvm::Argument &arg : fun->args())
    rename_value(arg, counter++);
  for (llvm::BasicBlock &bb : *fun)
    counter = rename_values_bb(bb, counter);
}
DiffResult diff(llvm::Function *src, llvm::Function *dst, DiffOptions options) {
  // COCKA2 TODO: potentially different initialization for DiffResult, where
  // DiffStats are being passed from the caller
  rename_values_func(src);
  rename_values_func(dst);
  DiffResult result;
  DiffStats *diff_stats = result.diff_stats;
  std::list<GumNode> gumnodes = {};

  // So that no initialization errors are emitted down the line
  auto start = high_resolution_clock::now();
  auto end = high_resolution_clock::now();
  double duration = 0.0;

  // Check the function signature for differences.
  if (not same_signature(src, dst))
    return result;

  // Add constraints
  ConstraintOptions constr_options;
  // if (infer_constraints(src, constr_options))
//     println("---- ASSUMPTIONS INSERTED INTO SRC FUNCTION ----");
  // else
    // println("---- ASSUMPTIONS NOT INSERTED INTO SRC FUNCTION ----");
  // if (infer_constraints(dst, constr_options))
    // println("---- ASSUMPTIONS INSERTED INTO DST FUNCTION ----");
  // else
    // println("---- ASSUMPTIONS NOT INSERTED INTO DST FUNCTION ----");
  // Fetch the region information.
  llvm::RegionInfo *src_regions = regions(src), *dst_regions = regions(dst);

  // Construct the gumtree.

  GumTree tree(src,
               dst,
               src_regions,
               dst_regions,
               options.refine_top_down,
               options.match_threshold,
               diff_stats,
               &gumnodes);

  // If either of the roots are unmatched, do nothing.
  // We need to validate the whole function!
  if (not tree.src->match or not tree.dst->match) {
    println("EARLY RETURN, roots do not match");
    return result;
  }

  // Collect all dirty nodes.
  if (options.gumtree_stats)
    start = high_resolution_clock::now();

  llvm::SmallVector<GumNode *> dirty = collect_dirty(tree.src, tree.dst);
  // Save all the matches and dirty nodes in the containers of the GumTree
  tree.save_matching();

  if (options.gumtree_stats) {
    end = high_resolution_clock::now();
    duration = duration_cast<microseconds>(end - start).count() / 1000000.0;
    diff_stats->dirty_duration = duration;
  }

  // Output the GumTree, if requested.
  

    // println("---- SRC TREE (", src->getName(), ") ----");
    // print(tree.src, true);
    // println("----");

    // println("---- DST TREE (", dst->getName(), ") ----");
    // print(tree.dst, true);
    // println("----");

    /*


    debugln("---- DST WHOLE FUNCTION (", dst->getName(), ") ----");
    debugln("---------- LOOP before dst --------");
    debugln(*dst_func);
    debugln("---------- LOOP after dst --------");
    debugln("-----------------------");
    */
  

  // If there are no dirty nodes, then we don't need to extract any nodes.
  if (!tree.is_dirty.size()) {
    println("EARLY RETURN, no dirty nodes");
    return result;
  }

  // Find the lowest common (matched) ancestor of all dirty nodes.
  if (options.gumtree_stats)
    start = high_resolution_clock::now();
  GumNode *lca = find_lca(tree.src, dirty);

  Match_Checker checker(&tree, lca);
  bool is_matching_correct = checker.check_matching();
  println(std::string("Is the current matching correct? ")
          + (is_matching_correct ? "yes" : "no") + "\n");

  if (is_matching_correct) {
    if (tree.is_dirty.size() > 1) {
      Match_Refiner refiner(&tree, lca, checker.local_matches);
      refiner.refine_matching();
      if (refiner.refine_successful) {
        checker.rematch_and_clean_values(refiner.new_local_matches,
                                         refiner.new_clean_nodes);
        bool is_new_matching_correct = checker.check_matching();
        if (is_new_matching_correct) {
          println("The refined matching is correct!");
          GumNode *new_lca = tree.compute_lca(checker.is_dirty);
          println("Is new_lca == lca? ", new_lca == lca);
          lca = new_lca;
        } else
          println(
              "The refined matching is incorrect; reverting to previous LCA validation");
      } else {
        println(
            "Match_Refiner did not successfully refine the matching (error occured); reverting to previous LCA validation");
      }
    } else
      println("Skipping matching refinement as there is only one dirty node");

  } else {
    println(
        "The initial matching is incorrect; reverting to full source validation");
    lca = tree.src;
  }

  if (options.gumtree_stats) {
    end = high_resolution_clock::now();

    duration = duration_cast<microseconds>(end - start).count() / 1000000.0;
    diff_stats->find_lca_duration = duration;
  }
  // Computing subtree/dirty subtree sizes for threshold computations

  llvm::DenseMap<GumNode *, unsigned> size;
  llvm::DenseMap<GumNode *, unsigned> dirty_size;

  subtree_sizes(tree.src, &size);
  dirty_subtree_sizes(tree.src, &dirty_size, dirty);

  if (options.gumtree_stats) {
    diff_stats->lca_computed = true;
    diff_stats->lca_dirty = lca->dirty;
    diff_stats->lca_height = lca->height;
    diff_stats->lca_subtree_size = size[lca];
    diff_stats->lca_dirty_subtree_size = dirty_size[lca];
  }
  /*
  { // Debug print.
    debugln("==== LOWEST COMMON MATCHED ANCESTORS ====");

    debugln("---- SRC TREE (", src->getName(), ") ----");
    debug(lca);
    debugln("----");

    debugln("---- DST TREE (", dst->getName(), ") ----");
    debug(lca->match);
    debugln("----");
    debugln("====");
  }
  */
  // Now that we have the matched ancestors, extract them for validation.
  GumNode *current = lca;
  // TOREMOVE
  // debugln("Subtree size: ", size[lca]);
  // debugln("Dirty subtree size: ", dirty_size[lca]);
  bool lca_whole_function = true;
  println("CONSIDERING FUNCTION " + src->getNameOrAsOperand() + "\n");
  {
    if (current && current != tree.src
        && !(current->parent == tree.src && tree.src->children.size() == 1)) {
      lca_whole_function = false;
      println("---- LCA IS NOT THE WHOLE FUNCTION ----");
      print("---- LCA IS A");
      if (lca->is_region) {
        print(" REGION ");
        print(lca->region->getNameStr());
      }
      if (lca->is_block) {
        print(" BLOCK ");
        print(lca->block->getNameOrAsOperand());
      }
      if (lca->is_instr) {
        print("N INSTRUCTION ");
        print(lca->instr->getNameOrAsOperand());
      }
      print(" ----\n");

    } else {
      println("---- LCA IS THE WHOLE FUNCTION ----");
    }
  }
  // Matchings between LLVM operands in SRC and TGT function. Only useful if LCA
  // is not the whole function.
  llvm::DenseMap<llvm::Value *, llvm::Value *> vmatchings;
  if (!lca_whole_function) {
    match_values(tree.src, tree.dst, &vmatchings);
  }
  // Extract nodes only if the LCA is not the whole function.
  while (!lca_whole_function and current and current != tree.src) {
    GumNode *match = current->match;
    NIFTY_ASSERT(match, "No match for LCA!");

    // Extract the regions.
    ExtractOptions extr_options;

    double duration_src, duration_tgt;
    if (options.gumtree_stats)
      start = clock_now();

    std::pair<llvm::Function *, llvm::Function *> extracted =
        extract_node(current, match, &vmatchings, extr_options);
    if (options.gumtree_stats) {
      end = clock_now();
      duration = compute_duration();
      diff_stats->extract_node_duration.emplace_back(duration);
    }
    llvm::Function *src_func = extracted.first;
    llvm::Function *dst_func = extracted.second;

    // Ensure that they were both created.
    NIFTY_ASSERT(src_func, "failed to extract src function");
    NIFTY_ASSERT(dst_func, "failed to extract dst function");

    // Record the pair.
    result.pairs[src_func] = dst_func;
    if (options.gumtree_stats)
      result.diff_stats->pairs_heights.emplace_back(match->height);

    /*
    { // Debug print
      debugln("---- SRC LCA FUNCTION ----");
      debugln(*src_func);
      debugln("----");
      debugln("---- DST LCA FUNCTION ----");
      debugln(*dst_func);
      debugln("----");
    }
    */

    // Walk up the tree.
    current = current->parent;
  }

  return result;
}

} // namespace nifty
