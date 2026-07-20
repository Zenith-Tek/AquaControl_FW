# The following lines of boilerplate have to be in your project's
# CMakeLists in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.5)

set(EXTRA_COMPONENT_DIRS ../components/lora)

# Project configuration
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(lora)

# Force CMake reconfiguration to detect main/idf_component.yml dependency

