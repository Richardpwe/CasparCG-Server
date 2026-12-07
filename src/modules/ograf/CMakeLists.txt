cmake_minimum_required(VERSION 3.28)
project(ograf)

# JSON Schema Draft 2020-12 is required by the EBU GDD schemas. Keep this
# header-only dependency private to OGraf and out of the server installation.
include(FetchContent)
set(OGRAF_JSONCONS_DOWNLOAD_NAME "jsoncons-v1.9.0.tar.gz")
set(OGRAF_JSONCONS_URL "https://github.com/danielaparker/jsoncons/archive/refs/tags/v1.9.0.tar.gz")
if (CASPARCG_DOWNLOAD_MIRROR AND
    NOT CASPARCG_DOWNLOAD_MIRROR STREQUAL "https://github.com/CasparCG/dependencies/releases/download/")
    string(REGEX REPLACE "/+$" "" OGRAF_JSONCONS_MIRROR "${CASPARCG_DOWNLOAD_MIRROR}")
    set(OGRAF_JSONCONS_URL "${OGRAF_JSONCONS_MIRROR}/jsoncons/${OGRAF_JSONCONS_DOWNLOAD_NAME}")
endif ()
set(OGRAF_JSONCONS_ARCHIVE "${CASPARCG_DOWNLOAD_CACHE}/${OGRAF_JSONCONS_DOWNLOAD_NAME}")
if (EXISTS "${OGRAF_JSONCONS_ARCHIVE}")
    # A cached archive can still be unpacked in a network-disconnected build.
    set(OGRAF_JSONCONS_URL "${OGRAF_JSONCONS_ARCHIVE}")
    set(FETCHCONTENT_FULLY_DISCONNECTED OFF)
endif ()
FetchContent_Declare(ograf_jsoncons
	URL "${OGRAF_JSONCONS_URL}"
	DOWNLOAD_DIR "${CASPARCG_DOWNLOAD_CACHE}"
	DOWNLOAD_NAME "${OGRAF_JSONCONS_DOWNLOAD_NAME}"
	URL_HASH SHA256=f1017b36e4e034acd5c0f5f616bacf5d7a161d6d3a43ff9ddb73fd8dca4d3cd9
	SOURCE_SUBDIR no-cmake-subproject
)
FetchContent_MakeAvailable(ograf_jsoncons)

set(SCHEMA_HEADERS
	ograf_schema_graphics.h
	ograf_schema_action.h
	ograf_schema_boolean_constraint.h
	ograf_schema_number_constraint.h
	ograf_schema_string_constraint.h
	ograf_schema_gdd_basic_types.h
	ograf_schema_gdd_types.h
	ograf_schema_gdd_object.h
	ograf_schema_gdd_playout_options.h
)

bin2c("spec/v1/json-schemas/graphics/schema.json" "ograf_schema_graphics.h" "caspar::ograf::schemas" "graphics")
bin2c("spec/v1/json-schemas/lib/action.json" "ograf_schema_action.h" "caspar::ograf::schemas" "action")
bin2c("spec/v1/json-schemas/lib/constraints/boolean.json" "ograf_schema_boolean_constraint.h" "caspar::ograf::schemas" "boolean_constraint")
bin2c("spec/v1/json-schemas/lib/constraints/number.json" "ograf_schema_number_constraint.h" "caspar::ograf::schemas" "number_constraint")
bin2c("spec/v1/json-schemas/lib/constraints/string.json" "ograf_schema_string_constraint.h" "caspar::ograf::schemas" "string_constraint")
bin2c("spec/v1/json-schemas/gdd/basic-types.json" "ograf_schema_gdd_basic_types.h" "caspar::ograf::schemas" "gdd_basic_types")
bin2c("spec/v1/json-schemas/gdd/gdd-types.json" "ograf_schema_gdd_types.h" "caspar::ograf::schemas" "gdd_types")
bin2c("spec/v1/json-schemas/gdd/object.json" "ograf_schema_gdd_object.h" "caspar::ograf::schemas" "gdd_object")
bin2c("spec/v1/json-schemas/gdd/playout-options.json" "ograf_schema_gdd_playout_options.h" "caspar::ograf::schemas" "gdd_playout_options")

set(MANIFEST_SOURCES
	manifest/manifest.cpp
	manifest/manifest.h
	manifest/registry.cpp
	manifest/registry.h
	manifest/schema_validator.cpp
	manifest/schema_validator.h

	boost_json.cpp
	${SCHEMA_HEADERS}
)

casparcg_add_library(ograf_manifest
	SOURCES ${MANIFEST_SOURCES}
)
target_include_directories(ograf_manifest PRIVATE
	${CMAKE_CURRENT_BINARY_DIR}
	${CMAKE_SOURCE_DIR}
	${ograf_jsoncons_SOURCE_DIR}/include
)
target_compile_definitions(ograf_manifest PRIVATE BOOST_JSON_NO_LIB)

if (UNIX)
    if (CASPARCG_BINARY_NAME STREQUAL "casparcg")
        install(FILES spec/v1/LICENSE.ebu-ograf DESTINATION ".")
    else ()
        install(FILES spec/v1/LICENSE.ebu-ograf DESTINATION "share/doc/${CASPARCG_BINARY_NAME}")
    endif ()
endif ()

if (BUILD_TESTING)
	add_subdirectory(tests)
endif ()
