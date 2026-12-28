#include "nifty/prompt.hh"
#include "nifty/assert.hh"

#include <cstdlib>
#include <curl/curl.h>
#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

/** Model Parameters */
#define IS_LITE_LLM 1
#define API_KEY_VARIABLE "BABYBEL_API_KEY"
#define MODEL "z-ai/glm-5.3-flash"
#define TEMPERATURE 1.0
#define TOP_P 0.95
#define REASONING_EFFORT "high"

#if IS_LITE_LLM
#  define NUM_RETRIES 1
#endif

namespace nifty {

std::string prompt_instructions =
    R"prompt_delim(You are given the result of fuzzy matching on the program structure tree of an LLVM function and its transformation, both in a JSON format. The goal is to find for each region/block/instruction the corresponding region/block/instruction which it has been transformed into, or which has been either added or removed in transformed function.

There are 2 keywords appearing in the matching:
- matched : this is where the algorithm was able to map the original entity to another one in the transformed function. An entity can only mapped to an entity of the same type in the different function, namely a source region can only be matched with a target region, a source block only with a target block, and a source instruction only with a target instruction.
- dirty: this tells whether the entity has been modified. An entity that was added or removed in either of the two functions is considered dirty. If an entity is unmatched, it is automatically dirty; unmatched means the entity was either added or removed.
	- An instruction is modified if it either uses different variables, uses them in a different order, or if the metadata of the instruction itself is changed.
	- A block is modified if its position in the control flow graph is changed. E.g. an additional edge in/out, less edges in/out, edges in to/out of differing blocks/regions. No edges in/out is also a valid configuration that is comparable. A block is NOT modified if its instructions change.
	- A region is modified if analogously its role in the program structure tree is different, and a modified block with a region does not make the region itself modified.
	- An entity is clean if it is not dirty.

Your goal is to refine the result of the matching, namely to identify further matching entities, and identify whether entities are correctly classified as clean or dirty. You are to do this via identifying which variables, although with syntactically different names, are used in similar instructions. Disregard what value they are computing, but rather focus on how it is later used.

Refine as much as possible without breaking any of the indicated rules. Return within a half a minute. Do not output a summary,nothing but the JSON object. I repeat, do not output anything other than the JSON object.

Output the matching refinement as a single JSON object (nothing else, no notes), which contains 2 objects with the following keys: new_local_matches, new_clean_nodes. Here is a description of what each of those objects must have:
- new_local_matches must be an array of the following objects: each objects contains two JSON values, one for "src" key with the value of src GumNode ID, and the other for "tgt" key with the value of tgt GumNode ID.
- new_clean_nodes must be an array of new clean source GumNodes, which must be given via their IDs.

  Here is the JSON representation of the GumTree to be refined:

        )prompt_delim";

void Match_Refiner::refine_matching() {
  this->refine_successful = false;
  // Calls the LLM for a refined matching, and the required response JSON
  // objects are stored in the respose_objects field
  call_llm();
  // Process the new matching details from the response
  process_new_local_matches();
  process_new_clean_nodes();
}
void Match_Refiner::call_llm() {

  const char *api_key = std::getenv(API_KEY_VARIABLE);
  if (!api_key) {
    debugln(API_KEY_VARIABLE, " is not set");
    return;
  }
  std::string model = MODEL;
  // TODO: convert the LCA GumTree's into a json object
  rapidjson::Document prompt_json;
  lca_to_json(prompt_json);
  rapidjson::StringBuffer p_buf;
  rapidjson::Writer<rapidjson::StringBuffer> p_w(p_buf);
  prompt_json.Accept(p_w);
  std::string prompt_json_string = p_buf.GetString();
  std::string prompt = prompt_instructions + prompt_json_string + "\n";
  std::cout << "The json part of the prompt is " << std::endl;
  std::cout << prompt_json_string << std::endl;
  // Construct the following JSON object
  // {"model": "CSCS-Inference/Qwen/Qwen3.8-27B-FP8",
  // "messages": [{"role": "user", "content": "prompt"}],
  // "temperature" : 1.0,
  // "top_p" : 0.95,
  // "reasoning_effort" : "max"
  // }

  rapidjson::StringBuffer buf;
  rapidjson::Writer<rapidjson::StringBuffer> w(buf);
  w.StartObject();

  w.Key("model");
  w.String(model.c_str());

  w.Key("messages");
  w.StartArray();
  w.StartObject();
  w.Key("role");
  w.String("user");
  w.Key("content");
  w.String(prompt.c_str());
  w.EndObject();
  w.EndArray();

  w.Key("temperature");
  w.Double(TEMPERATURE);

  w.Key("top_p");
  w.Double(TOP_P);

  w.Key("reasoning_effort");
  w.String(REASONING_EFFORT);

  if (IS_LITE_LLM) {
    w.Key("num_retries");
    w.Int(NUM_RETRIES);
  }

  w.EndObject();

  // Defining the headers
  CURL *curl = curl_easy_init();
  std::string auth = std::string("Authorization: Bearer ") + api_key;
  curl_slist *headers = nullptr;
  headers = curl_slist_append(headers, auth.c_str());
  headers = curl_slist_append(headers, "Content-Type: application/json");

  // HTTP request configuration
  std::string llm_response;
  auto append = [](char *data, size_t size, size_t n, void *out) -> size_t {
    static_cast<std::string *>(out)->append(data, size * n);
    return size * n;
  };
  curl_easy_setopt(curl,
                   CURLOPT_URL,
                   "https://babybel-1.cs.northwestern.edu/v1/chat/completions");
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
  curl_easy_setopt(curl, CURLOPT_POSTFIELDS, buf.GetString());
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, +append);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &llm_response);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, 60L);
  // Send the prompt
  CURLcode rc = curl_easy_perform(curl);
  long status = 0;
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
  curl_slist_free_all(headers);
  curl_easy_cleanup(curl);
  if (!llm_response.empty())
    this->parse_json_from_response(llm_response);
  else
    debugln("The output of an LLM is empty\n");
  return;
}

void Match_Refiner::lca_to_json(rapidjson::Document &lca_json) {
  lca_json.SetObject();
  auto &a = lca_json.GetAllocator();

  // SRC object
  rapidjson::Value src_val(rapidjson::kObjectType);
  rapidjson::Value::Object src_obj = src_val.GetObject();
  lca_to_json_node(src_obj, a, tree->src);
  lca_json.AddMember("src", src_obj, a);

  // TGT object
  rapidjson::Value tgt_val(rapidjson::kObjectType);
  rapidjson::Value::Object tgt_obj = tgt_val.GetObject();
  lca_to_json_node(tgt_obj, a, tree->dst);
  lca_json.AddMember("tgt", tgt_obj, a);
}
//@brief Construct the new JSON object for the corresponding GumNode
void Match_Refiner::lca_to_json_node(rapidjson::Value::Object &obj,
                                     rapidjson::Document::AllocatorType &a,
                                     GumNode *node) {
  NIFTY_ASSERT(node, std::string("NULL GumNode passed to ") + __FUNCTION__);
  NIFTY_ASSERT(node->get_type() != -1,
               std::string("A GumNode with an invalid type was passed to ")
                   + __FUNCTION__);
  // TODO or not TODO: the label might help the LLM see syntactic similarity
  // id, type, label
  // for source nodes additionally match and dirty
  int id = node->idx;

  std::string type;
  switch (node->get_type()) {
    case 0:
      type = "region";
      break;
    case 1:
      type = "block";
      break;
    case 2:
      type = "instruction";
      break;
  }

  std::string label;
  llvm::raw_string_ostream label_stream(label);
  switch (node->get_type()) {
    case 0:
      node->region->print(label_stream);
      break;
    case 1:
      node->block->printAsOperand(label_stream);
      break;
    case 2:
      node->instr->print(label_stream);
      break;
  }

  obj.AddMember("ID", node->idx, a);
  obj.AddMember("type", rapidjson::Value(type.c_str(), a), a);
  obj.AddMember("label", rapidjson::Value(label.c_str(), a), a);

  if (node->is_source) {
    int match = -1;
    if (GumNode *match_node = tree->get_match_or_null(node))
      match = match_node->idx;
    bool dirty = tree->is_dirty.contains(node->idx);

    obj.AddMember("match", match, a);
    obj.AddMember("dirty", dirty, a);
  }

  // Children
  rapidjson::Value children(rapidjson::kArrayType);
  for (GumNode *child : node->children) {
    rapidjson::Value new_child_val(rapidjson::kObjectType);
    rapidjson::Value::Object child_obj = new_child_val.GetObject();
    lca_to_json_node(child_obj, a, child);
    children.PushBack(new_child_val, a);
  }
  obj.AddMember("children", children, a);
}

void Match_Refiner::parse_json_from_response(std::string &llm_response) {
  std::cout << "RESPONSE FROM AN LLM: \n" << llm_response << std::endl;
  rapidjson::Document response;
  response.Parse(llm_response.c_str());

  // Check whether it parses and follows the rules
  if (response.HasParseError()) {
    debugln("Response given by an LLM has a parse error\n");
    return;
  }
  if (!response.IsObject()) {
    debugln("Response given by an LLM is not an object\n");
    return;
  }
  // Extract the response itself: choices -> message ->
  // content
  auto choices = response.FindMember("choices");
  if (choices == response.MemberEnd()) {
    debugln("LLM response does not have the choices field\n");
    return;
  }

  auto &choice = choices->value[0];
  auto message = choice.FindMember("message");
  if (message == choice.MemberEnd()) {
    debugln("LLM response does not have the message field\n");
    return;
  }
  auto content = message->value.FindMember("content");
  if (content == message->value.MemberEnd()) {
    debugln("LLM response does not have the content field\n");
    return;
  }
  // Parse the answer itself
  std::string content_string = content->value.GetString();
  response_objects.Parse(content_string.c_str());
  if (response_objects.HasParseError()) {
    debugln("The response of the LLM has a parse error\n");
    return;
  }
  if (!response_objects.IsObject()) {
    debugln("The response of the LLM is not a JSON object\n");
    return;
  }

  refine_successful = true;
  return;
}
//@brief Function that expands the local matches with new
// matches indicated in
// the correspodning JSON Object returned by the LLM
void Match_Refiner::process_new_local_matches() {
  // Verify the new_local_matches field exists
  if (!response_objects.HasMember("new_local_matches")) {
    debugln("The LLM response does not have a new_local_matches field\n");
    return;
  }

  // new_local_matches must be an array
  if (!response_objects["new_local_matches"].IsArray()) {
    debugln("The new_local_matches field must be an array of integer pairs\n");
    return;
  }

  // Loop through all new matches
  for (const auto &pair : response_objects["new_local_matches"].GetArray()) {
    if (!pair.IsObject()) {
      debugln("An entry in new_local_matches must be an object");
      return;
    }
    auto pair_obj = pair.GetObject();
    if (pair_obj.MemberCount() != 2) {
      debugln("An entry in new_local_matches must have exactly 2 entries");
      return;
    }
    if (!pair_obj.HasMember("src") || !pair_obj.HasMember("tgt")) {
      debugln("An entry in new_local_matches must have a src and a tgt entry");
      return;
    }

    if (!pair_obj["src"].IsInt() || !pair_obj["tgt"].IsInt()) {
      debugln("A mapping in new_local_matches must have only integer values");
      return;
    }

    int src_id = pair_obj["src"].GetInt();
    int tgt_id = pair_obj["tgt"].GetInt();
    // Check if both of those IDs are valid
    if (!tree->node_ids.count(src_id) || !tree->node_ids.count(tgt_id)) {
      debugln(
          "A mapping provided in new_local_matches does not indicate valid GumNode IDs");
      return;
    }
    this->new_local_matches[src_id] = tgt_id;
  }
}

void Match_Refiner::process_new_clean_nodes() {
  std::cout << "Processing new clean nodes\n";
  if (!response_objects.HasMember("new_clean_nodes")) {
    debugln("The LLM response does not have a new_clean_nodes field\n");
    return;
  }

  // new_clean_nodes must be an array
  if (!response_objects["new_clean_nodes"].IsArray()) {
    debugln("The new_clean_nodes field must be an array\n");
    return;
  }

  // Loop through all new clean nodes
  for (const auto &node : response_objects["new_clean_nodes"].GetArray()) {
    if (!node.IsInt()) {
      debugln("All entries in new_clean_nodes array must be IDs (integers)!");
      return;
    }

    // Check that there exists a GumNode with such ID
    if (!tree->node_ids.count(node.GetInt())) {
      debugln("There does not exist a GumNode with ID %d", node.GetInt());
      return;
    }
    std::cout << "New clean GumNode: " << node.GetInt() << std::endl;
    this->new_clean_nodes.insert(node.GetInt());
  }
  return;
}
} // namespace nifty