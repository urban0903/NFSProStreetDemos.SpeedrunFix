cmake_minimum_required(VERSION 3.20)
project(NFSProStreetDemosSpeedrunFix LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_library(NFSProStreetDemos.SpeedrunFix SHARED src/dllmain.cpp)

set_target_properties(NFSProStreetDemos.SpeedrunFix PROPERTIES
    PREFIX ""
    SUFFIX ".asi"
    OUTPUT_NAME "NFSProStreetDemos.SpeedrunFix"
)

if (MSVC)
    target_compile_options(NFSProStreetDemos.SpeedrunFix PRIVATE /W4 /O2 /MT)
    target_link_options(NFSProStreetDemos.SpeedrunFix PRIVATE /OPT:REF /OPT:ICF)
endif()

target_link_libraries(NFSProStreetDemos.SpeedrunFix PRIVATE advapi32 user32)
