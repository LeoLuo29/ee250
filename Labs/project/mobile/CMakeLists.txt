# IPS mobile firmware: WiFi FTM initiator + on-device 3D position solver.
cmake_minimum_required(VERSION 3.22)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# Build only the components main/ actually depends on.
idf_build_set_property(MINIMAL_BUILD ON)
project(ips_mobile)
