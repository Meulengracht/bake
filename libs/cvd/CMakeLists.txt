set (GENERATED_SRCS
    ${CMAKE_BINARY_DIR}/protocols/chef_cvd_service_client.c
)
set_source_files_properties(${GENERATED_SRCS} PROPERTIES GENERATED TRUE)

set(SRCS
    cache.c
    client.c
    context_create.c
    context_destroy.c
    step_clean.c
    step_container.c
    step_make.c
    step_pack.c
    step_source.c
)

add_library(libcvd STATIC ${GENERATED_SRCS} ${SRCS})
add_dependencies(libcvd service_client)
target_include_directories(libcvd PRIVATE ${CMAKE_BINARY_DIR}/protocols)
target_include_directories(libcvd PUBLIC include)
target_link_libraries(libcvd PUBLIC containerv gracht jansson common dirconf platform store)

if (BUILD_TESTING)
    add_executable(cvd_context_test tests/test_context.c)
    target_include_directories(cvd_context_test PRIVATE ${CMAKE_BINARY_DIR}/protocols)
    target_link_libraries(cvd_context_test PRIVATE libcvd)
    add_test(NAME cvd_context COMMAND cvd_context_test)
endif()
