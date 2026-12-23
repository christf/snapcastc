add_executable(fuzz-client client_fuzz.c $<TARGET_OBJECTS:client_deps> $<TARGET_OBJECTS:common_libs>)
add_executable(fuzz-server server_fuzz.c $<TARGET_OBJECTS:server_deps> $<TARGET_OBJECTS:common_libs>)

foreach(target fuzz-client fuzz-server)
	target_include_directories(${target} PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_BINARY_DIR}/src)
	target_compile_options(${target} PRIVATE -std=gnu11 -Wall -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer -g)
	target_link_options(${target} PRIVATE -fsanitize=fuzzer,address,undefined)
	target_link_libraries(${target} ${JSON_C_LIBRARIES} ${ALSA_LIBRARIES})
endforeach()
