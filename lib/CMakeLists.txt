add_library(
  nifty_core
  STATIC
  
  regions.cc
  strip.cc
  extract.cc
  diff.cc
  gumtree.cc
  print.cc
  constraints.cc
  prompt.cc
  checker.cc
)

target_include_directories(nifty_core PUBLIC
  $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>
  # COCKA2 TODO: make it a variable 
  /tank/llatifova/programs/rapidjson/include  
)

target_link_libraries(nifty_core PUBLIC CURL::libcurl)

install(TARGETS nifty_core
  EXPORT NiftyTargets
  ARCHIVE DESTINATION lib
)
