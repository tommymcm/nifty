#include "nifty/prompt.hh"
#include "nifty/assert.hh"

#include <cstdlib>
#include <curl/curl.h>
#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

namespace nifty {

void Match_Refiner::call_llm() {
  // As of now, as to send an empty JSON object

  const char *api_key = std::getenv("OPENAI_API_KEY");
  if (!api_key) {
    debugln("OPEN_API_KEY is not set");
    return;
  }
  std::string model = "CSCS-Inference/Qwen/Qwen3.8-27B-FP8";
  std::string prompt_string =
      "Return a JSON object with empty JSON objects, each having a key out of the following: new_local_matches, new_clean_regions, new_clean_blocks, new_clean_instructions. Do not return anything else.";
  // Construct the following JSON object
  // {"model": "CSCS-Inference/Qwen/Qwen3.8-27B-FP8", "messages": [{"role":
  // "user", "content": "prompt"}]}}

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
  w.String(prompt_string.c_str());
  w.EndObject();
  w.EndArray();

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
                   "https://api.swissai.svc.cscs.ch/v1/chat/completions");
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
  curl_easy_setopt(curl, CURLOPT_POSTFIELDS, buf.GetString());
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, +append);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &llm_response);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, 300L);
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

void Match_Refiner::parse_json_from_response(std::string &llm_response) {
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
  // Extract the response itself: choices -> message -> content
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

  // Process all new fields
  process_new_local_matches();
  return;
}
//@brief Function that expands the local matches with new matches indicated in
// the correspodning JSON Object returned by the LLM
void Match_Refiner::process_new_local_matches() {
  // Verify the new_local_matches field exists
  if (!response_objects.HasMember("new_local_matches")) {
    debugln("The LLM response does not have a new_local_matches field\n");
    return;
  }

  // new_local_matches must be an object
  if (!response_objects["new_local_matches"].IsObject()) {
    debugln("The new_local_matches field must be an object\n");
    return;
  }

  // Loop through all new matches
  for (const auto &pair : response_objects["new_local_matches"].GetObject())
    this->local_matches[pair.name.GetString()] = pair.value.GetString();
}
} // namespace nifty