add_executable(ograf_manifest_tests
	test_main.cpp
	manifest_test.cpp
	registry_test.cpp
	action_dispatcher_test.cpp
	action_parameters_test.cpp
	graphic_runtime_test.cpp
	stage_transaction_test.cpp
	legacy_cg_proxy_test.cpp
	request_policy_test.cpp
	router_test.cpp
)

if (WIN32)
    target_sources(ograf_manifest_tests PRIVATE package_publication_win_test.cpp)
endif ()

set_target_properties(ograf_manifest_tests PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)
target_compile_definitions(ograf_manifest_tests PRIVATE
	BOOST_JSON_NO_LIB
	OGRAF_TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/fixtures"
	OGRAF_OPENAPI_SNAPSHOT="${CMAKE_CURRENT_SOURCE_DIR}/../spec/v1/open-api/server-api.yaml"
)
target_include_directories(ograf_manifest_tests PRIVATE
	${CMAKE_SOURCE_DIR}
)
target_include_directories(ograf_manifest_tests SYSTEM PRIVATE
	${BOOST_INCLUDE_PATH}
)
target_link_libraries(ograf_manifest_tests PRIVATE ograf_api ograf_bridge ograf_manifest web_policy core TBB::tbb GLEW::glew)
if (NOT MSVC)
	target_link_libraries(ograf_manifest_tests PRIVATE ${Boost_LIBRARIES})
endif ()
casparcg_add_build_dependencies(ograf_manifest_tests)

set_target_properties(ograf_manifest_tests PROPERTIES FOLDER tests)
add_test(NAME ograf.manifest COMMAND ograf_manifest_tests)

find_program(NODE_EXECUTABLE NAMES node nodejs)
if (DEFINED ENV{CI} AND NOT "$ENV{CI}" STREQUAL "" AND NOT NODE_EXECUTABLE)
	message(FATAL_ERROR "Node.js is required for the OGraf host test in CI")
endif ()
if (NODE_EXECUTABLE)
	add_test(
		NAME ograf.host
		COMMAND ${NODE_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/host_runtime_test.mjs
			${CMAKE_CURRENT_SOURCE_DIR}/../host/ograf_host.html
			${CMAKE_CURRENT_SOURCE_DIR}/fixtures
	)
	set(OGRAF_OPENAPI_CAPTURE "${CMAKE_CURRENT_BINARY_DIR}/ograf-openapi-responses.json")
	add_test(
		NAME ograf.openapi.capture
		COMMAND $<TARGET_FILE:ograf_manifest_tests> --run_test=api_openapi_contract_capture --log_level=nothing
	)
	set_tests_properties(ograf.openapi.capture PROPERTIES
		ENVIRONMENT "OGRAF_OPENAPI_CAPTURE=${OGRAF_OPENAPI_CAPTURE}"
		FIXTURES_SETUP ograf-openapi-capture
	)
	add_test(
		NAME ograf.openapi
		COMMAND ${NODE_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/openapi_contract_test.mjs
			${CMAKE_CURRENT_SOURCE_DIR}/../spec/v1/open-api/server-api.yaml
			${OGRAF_OPENAPI_CAPTURE}
	)
	set_tests_properties(ograf.openapi PROPERTIES FIXTURES_REQUIRED ograf-openapi-capture)
endif ()
