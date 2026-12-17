cmake_minimum_required(VERSION 3.16)
project(vfs_davix C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

find_package(PkgConfig REQUIRED)
pkg_check_modules(DAVIXPLUS REQUIRED davix+)

set(SAMBA_SOURCE_DIR "" CACHE PATH "Configured Samba source tree (same version as runtime smbd)")
if(NOT SAMBA_SOURCE_DIR)
  message(FATAL_ERROR "SAMBA_SOURCE_DIR must point at a configured Samba source tree")
endif()

set(SAMBA_INCLUDES
  ${SAMBA_SOURCE_DIR}
  ${SAMBA_SOURCE_DIR}/include
  ${SAMBA_SOURCE_DIR}/lib
  ${SAMBA_SOURCE_DIR}/lib/replace
  ${SAMBA_SOURCE_DIR}/lib/util
  ${SAMBA_SOURCE_DIR}/lib/tevent
  ${SAMBA_SOURCE_DIR}/lib/talloc
  ${SAMBA_SOURCE_DIR}/source3
  ${SAMBA_SOURCE_DIR}/source3/include
  ${SAMBA_SOURCE_DIR}/source3/lib
  ${SAMBA_SOURCE_DIR}/source3/smbd
  ${SAMBA_SOURCE_DIR}/bin/default
  ${SAMBA_SOURCE_DIR}/bin/default/include
  ${SAMBA_SOURCE_DIR}/bin/default/source3
  ${SAMBA_SOURCE_DIR}/bin/default/lib
  ${SAMBA_SOURCE_DIR}/bin/default/lib/util
)

add_library(davix MODULE
  src/vfs_davix.c
  src/vfs_davix_occ.c
)
set_target_properties(davix PROPERTIES
  PREFIX ""
  OUTPUT_NAME "davix"
  SUFFIX ".so"
)
target_include_directories(davix PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${DAVIXPLUS_INCLUDE_DIRS}
  ${SAMBA_INCLUDES}
)
target_compile_definitions(davix PRIVATE
  _SAMBA_BUILD_=4
  HAVE_CONFIG_H
)
target_compile_options(davix PRIVATE
  ${DAVIXPLUS_CFLAGS_OTHER}
  -fPIC
  -Wall
  -Wextra
  -Wno-unused-parameter
)
# $ORIGIN is /usr/lib64/samba/vfs → ../../ is /usr/lib64 (bundled libdavix+).
# smbd provides talloc/tevent/Samba symbols at dlopen.
target_link_options(davix PRIVATE
  "-Wl,--allow-shlib-undefined"
  "-Wl,-rpath,\$ORIGIN/../.."
)
target_link_libraries(davix PRIVATE
  ${DAVIXPLUS_LIBRARIES}
  pthread
  rt
)
target_link_directories(davix PRIVATE ${DAVIXPLUS_LIBRARY_DIRS})

include(GNUInstallDirs)
install(TARGETS davix LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}/samba/vfs)
