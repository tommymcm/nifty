#ifndef NIFTY_PROMPT_H
#define NIFTY_PROMPT_H

#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

#include "nifty/gumtree.hh"

// Using refine_match instead of refine to disambiguate between matching
// refinement and program refinement

/* Design:
        1. GumNode calls prompt.refine_match
        2. prompt.refine_match converts the GumTree into JSON
        3. prompt.refine_match sends the prompt with the JSON file to an LLM
        4. prompt.refine_match receives the refined version, and incorporates
   the changes accordingly into a new GumTree
        5. prompt.refine_match returns

    Match_Refiner struct
        1. GumTree
        2. new_local_matches JSON object
        3. new_clean_regions JSON object
        4. new_clean_blocks JSON object
        5. new_clean_instructions JSON object
        6. COCKA2 TODO: fields for an API call

    Match_Refiner functions
    1. expand_local_matches: expanding an already partially filled out
   llvm::StringMap<std::string> with new matches given via LLM JSON object
        - tree_to_json: converting a GumNode into a JSON Object
        - call_llm: send and receive prompt
        - parse_json_from_llm: parse the json objects from the LLM
        - refine_match: tree_to_json -> call_llm -> json_to_tree
*/
namespace nifty {

struct Match_Refiner {
  GumTree *tree;
  GumNode *lca;

  // Will contain only newly matched values
  llvm::DenseMap<int, int> new_local_matches;
  // Will contain newly cleaned up GumNode IDs
  llvm::DenseSet<int> new_clean_nodes;

  rapidjson::Document response_objects;
  // To avoid crashes when the response of an LLM does not follow the guidelines
  bool refine_successful = false;

  Match_Refiner(GumTree *tree,
                GumNode *lca,
                llvm::StringMap<std::string> &local_matches)
    : tree(tree),
      lca(lca){};

  // The whole refinement
  void refine_matching();
  // TODO: Before the prompt
  // The prompt
  void call_llm();
  void lca_to_json(rapidjson::Document &lca_json);
  void lca_to_json_node(rapidjson::Value::Object &obj,
                        rapidjson::Document::AllocatorType &a,
                        GumNode *node);
  // TODO: After the prompt
  void parse_json_from_response(std::string &response);
  void process_new_local_matches();
  void process_new_clean_nodes();
};

} // namespace nifty
#endif // NIFTY_PROMPT_H