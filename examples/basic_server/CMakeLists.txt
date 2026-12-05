add_executable(sioxx_basic_server main.cpp)
target_link_libraries(sioxx_basic_server PRIVATE sioxx::sioxx)
set_target_properties(sioxx_basic_server PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}")
