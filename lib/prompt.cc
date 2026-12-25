#include "nifty/prompt.hh"
#include "nifty/assert.hh"

#include <cstdlib>
#include <rapidjson/document.h>

namespace nifty {

//@brief Function that expands the local matches with new matches indicated in
// the correspodning JSON Object returned by the LLM
void Match_Refiner::expand_local_matches() {
  // The new_local_matches must be a standalone object
  NIFTY_ASSERT(this->new_local_matches.IsObject(),
               "new_local_matches must be a standalone object!\n");

  // Loop through all new matches
  for (const auto &pair : this->new_local_matches.GetObject())
    this->local_matches[pair.name.GetString()] = pair.value.GetString();
}
} // namespace nifty