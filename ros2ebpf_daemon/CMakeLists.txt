cmake_minimum_required(VERSION 3.16)
project(ros2ebpf_daemon VERSION 0.1.0 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()
add_compile_options(-Wall -Wextra -Wno-unused-parameter -Wno-unused-result -D_GNU_SOURCE)

find_package(ament_cmake REQUIRED)
find_package(ros2ebpf_exporter REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBBPF REQUIRED IMPORTED_TARGET libbpf>=1.0)
pkg_check_modules(YAML REQUIRED IMPORTED_TARGET yaml-0.1)
pkg_check_modules(JSONC REQUIRED IMPORTED_TARGET json-c)

# ros2ebpf/maps.h is shared with the BPF programs (compiled below outside of CMake's C toolchain)
set(EXPORTER_INCLUDE ${ros2ebpf_exporter_INCLUDE_DIRS})

# ---- BPF objects + skeletons ------------------------------------------------
find_program(BPF_CLANG NAMES clang clang-21 clang-20 clang-19 clang-18 clang-17 clang-16 clang-15 REQUIRED)
# bpftool: a package of its own on Ubuntu 26.04. On Ubuntu 24.04 (Jazzy) `bpftool` on PATH is the
# wrapper of linux-tools-common, which only runs the binary built for the running kernel
# (`uname -r`), and a container or the build farm has another kernel than its host's packages:
# the binary of linux-tools-generic under /usr/lib/linux-tools* is the one that works anywhere.
file(GLOB BPFTOOL_LINUX_TOOLS /usr/lib/linux-tools-*/bpftool /usr/lib/linux-tools/*/bpftool)
set(BPFTOOL_CANDIDATES)
find_program(BPFTOOL_ON_PATH NAMES bpftool)
if(BPFTOOL_ON_PATH)
  list(APPEND BPFTOOL_CANDIDATES ${BPFTOOL_ON_PATH})
endif()
list(SORT BPFTOOL_LINUX_TOOLS COMPARE NATURAL ORDER DESCENDING)
list(APPEND BPFTOOL_CANDIDATES ${BPFTOOL_LINUX_TOOLS})
if(NOT BPFTOOL)
  foreach(candidate ${BPFTOOL_CANDIDATES})
    execute_process(COMMAND ${candidate} version RESULT_VARIABLE rc OUTPUT_QUIET ERROR_QUIET)
    if(rc EQUAL 0)
      set(BPFTOOL ${candidate} CACHE FILEPATH "bpftool (gen skeleton)")
      break()
    endif()
  endforeach()
endif()
if(NOT BPFTOOL)
  message(FATAL_ERROR "no working bpftool: install bpftool (Ubuntu 26.04) or linux-tools-generic "
                      "(Ubuntu 24.04), or pass -DBPFTOOL=<path>; tried: ${BPFTOOL_CANDIDATES}")
endif()
message(STATUS "bpftool: ${BPFTOOL}")

if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|amd64")
  set(BPF_ARCH x86)
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
  set(BPF_ARCH arm64)
else()
  message(FATAL_ERROR "unsupported CMAKE_SYSTEM_PROCESSOR ${CMAKE_SYSTEM_PROCESSOR} (x86_64 and aarch64 only)")
endif()
set(BPF_TARGET_ARCH ${BPF_ARCH} CACHE STRING "BPF target arch: x86 or arm64 (override for cross builds)")

set(BPF_DIR ${CMAKE_CURRENT_SOURCE_DIR}/bpf)
set(GEN_DIR ${CMAKE_CURRENT_BINARY_DIR}/gen)
file(MAKE_DIRECTORY ${GEN_DIR})

# -mcpu=v2: the instruction set every supported kernel (>= 5.8) accepts. Without it a recent clang
# (seen with 21) picks a newer one, and Linux 5.8 refuses the objects with "BPF_STX uses reserved
# fields" (#28).
foreach(prog rmw_probes udp_drops)
  add_custom_command(
    OUTPUT ${GEN_DIR}/${prog}.bpf.o
    COMMAND ${BPF_CLANG} -g -O2 -target bpf -mcpu=v2 -D__TARGET_ARCH_${BPF_TARGET_ARCH}
            -I${BPF_DIR} -I${EXPORTER_INCLUDE} ${LIBBPF_CFLAGS}
            -Wall -Wno-unused-function
            -c ${BPF_DIR}/${prog}.bpf.c -o ${GEN_DIR}/${prog}.bpf.o
    DEPENDS ${BPF_DIR}/${prog}.bpf.c ${BPF_DIR}/vmlinux_min.h ${EXPORTER_INCLUDE}/ros2ebpf/maps.h
    COMMENT "clang -target bpf ${prog}.bpf.c"
    VERBATIM)
  add_custom_command(
    OUTPUT ${GEN_DIR}/${prog}.skel.h
    COMMAND ${BPFTOOL} gen skeleton ${GEN_DIR}/${prog}.bpf.o > ${GEN_DIR}/${prog}.skel.h
    DEPENDS ${GEN_DIR}/${prog}.bpf.o
    COMMENT "bpftool gen skeleton ${prog}"
    VERBATIM)
  list(APPEND SKELETONS ${GEN_DIR}/${prog}.skel.h)
endforeach()
add_custom_target(bpf_skeletons DEPENDS ${SKELETONS})

# ---- daemon ---------------------------------------------------------------
add_executable(ros2ebpfd
  src/main.c src/config.c src/log.c src/offsets.c src/probes.c src/identity.c src/udpmap.c src/control.c)
add_dependencies(ros2ebpfd bpf_skeletons)
target_include_directories(ros2ebpfd PRIVATE ${GEN_DIR} src)
target_compile_definitions(ros2ebpfd PRIVATE ROS2EBPFD_VERSION="${PROJECT_VERSION}")
target_link_libraries(ros2ebpfd PRIVATE
  ros2ebpf_exporter::ros2ebpf_exporter PkgConfig::LIBBPF PkgConfig::YAML PkgConfig::JSONC)

add_executable(ros2ebpf-ctl src/ros2ebpf-ctl.c)
target_link_libraries(ros2ebpf-ctl PRIVATE PkgConfig::JSONC)

# ---- tests ----------------------------------------------------------------
option(BUILD_TESTING "Build daemon unit tests" ON)
if(BUILD_TESTING)
  find_package(ament_cmake_test REQUIRED)
  add_executable(test_config test/test_config.c src/config.c src/log.c src/offsets.c)
  target_include_directories(test_config PRIVATE src ${EXPORTER_INCLUDE})
  target_link_libraries(test_config PRIVATE PkgConfig::YAML)
  ament_add_test(test_config
    COMMAND "$<TARGET_FILE:test_config>" ${CMAKE_CURRENT_SOURCE_DIR}/test
    GENERATE_RESULT_FOR_RETURN_CODE_ZERO)
  # the log sinks against a datagram socket of its own: no journald, no root
  add_executable(test_log test/test_log.c src/log.c)
  target_include_directories(test_log PRIVATE src)
  ament_add_test(test_log
    COMMAND "$<TARGET_FILE:test_log>"
    GENERATE_RESULT_FOR_RETURN_CODE_ZERO)
  # the control protocol on bytes as a connection delivers them, and a client that stays (#20)
  add_executable(test_control test/test_control.c src/control.c src/log.c)
  target_include_directories(test_control PRIVATE src)
  target_link_libraries(test_control PRIVATE ros2ebpf_exporter::ros2ebpf_exporter PkgConfig::JSONC)
  ament_add_test(test_control
    COMMAND "$<TARGET_FILE:test_control>"
    GENERATE_RESULT_FOR_RETURN_CODE_ZERO)
endif()

# ---- install --------------------------------------------------------------
# Executables: bin/ so they are on PATH (`ros2 ebpf start`, containers), lib/<pkg>/ for `ros2 run`.
install(TARGETS ros2ebpfd ros2ebpf-ctl RUNTIME DESTINATION bin)
install(TARGETS ros2ebpfd ros2ebpf-ctl RUNTIME DESTINATION lib/${PROJECT_NAME})

# example configs: <prefix>/etc/ros2ebpf (the daemon reads /etc/ros2ebpf/config.yaml)
install(FILES config/config.example.yaml config/expectations.example.yaml
  DESTINATION etc/ros2ebpf)
install(PROGRAMS offsets/gen.sh DESTINATION share/${PROJECT_NAME}/offsets)
install(FILES offsets/README.md DESTINATION share/${PROJECT_NAME}/offsets)
install(FILES ${GEN_DIR}/rmw_probes.bpf.o ${GEN_DIR}/udp_drops.bpf.o
  DESTINATION share/${PROJECT_NAME}/bpf)



ament_package()
