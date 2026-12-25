# The static runtime of MinGW brings several megabytes of debug data into every file.
function(eosr_drop_debug_data target)
    if(MINGW)
        target_link_options(${target} PRIVATE $<$<CONFIG:Release>:-s>)
    endif()
endfunction()

if(UNIX AND NOT APPLE)
    # Some distributions package the static libstdc++ separately.
    include(CheckCXXSourceCompiles)
    set(CMAKE_REQUIRED_LINK_OPTIONS -static-libgcc -static-libstdc++)
    check_cxx_source_compiles("#include <string>\nint main(int c, char** v){return std::string(v[0]).size() == 0;}"
        EOSR_HAVE_STATIC_LIBSTDCXX)
    unset(CMAKE_REQUIRED_LINK_OPTIONS)
endif()

# A program that starts without a C++ runtime installed beside it.
function(eosr_self_contained target)
    if(MINGW)
        target_link_options(${target} PRIVATE -static -static-libgcc -static-libstdc++)
    elseif(EOSR_HAVE_STATIC_LIBSTDCXX)
        target_link_options(${target} PRIVATE -static-libgcc -static-libstdc++)
    endif()
    eosr_drop_debug_data(${target})
endfunction()
