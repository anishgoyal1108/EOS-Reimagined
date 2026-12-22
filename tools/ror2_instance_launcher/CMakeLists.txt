cmake_minimum_required(VERSION 3.20)
project(ror2_instance_launcher LANGUAGES CXX)

add_library(ror2_instance_launcher_contract STATIC launcher_contract.cpp)
target_compile_features(ror2_instance_launcher_contract PUBLIC cxx_std_17)
target_compile_definitions(ror2_instance_launcher_contract PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(ror2_instance_launcher_contract PUBLIC shell32)

add_executable(ror2_instance_launcher WIN32 launcher.cpp)
target_compile_features(ror2_instance_launcher PRIVATE cxx_std_17)
target_compile_definitions(ror2_instance_launcher PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(ror2_instance_launcher PRIVATE bcrypt ror2_instance_launcher_contract)

if(MSVC)
    target_compile_options(ror2_instance_launcher_contract PRIVATE /W4 /permissive- /EHsc)
    target_compile_options(ror2_instance_launcher PRIVATE /W4 /permissive- /EHsc)
    # The controller pins the staged launcher by SHA-256. Keep clean Release rebuilds
    # byte-for-byte reproducible so the checked-in pin describes the source build.
    target_link_options(ror2_instance_launcher PRIVATE $<$<CONFIG:Release>:/Brepro>)
endif()

include(CTest)
if(BUILD_TESTING)
    add_executable(ror2_instance_launcher_tests launcher_contract_tests.cpp)
    target_link_libraries(ror2_instance_launcher_tests PRIVATE ror2_instance_launcher_contract)
    if(MSVC)
        target_compile_options(ror2_instance_launcher_tests PRIVATE /W4 /permissive- /EHsc)
    endif()
    add_test(NAME ror2_instance_launcher_contract COMMAND ror2_instance_launcher_tests)
endif()
