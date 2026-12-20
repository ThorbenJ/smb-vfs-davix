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

# Do not add lib/util: it shadows POSIX <signal.h> and <time.h>.
set(SAMBA_INCLUDES
  ${SAMBA_SOURCE_DIR}/bin/default
  ${SAMBA_SOURCE_DIR}/bin/default/include
  ${SAMBA_SOURCE_DIR}/bin/default/include/public
  ${SAMBA_SOURCE_DIR}/bin/default/source3
  ${SAMBA_SOURCE_DIR}/bin/default/librpc
  ${SAMBA_SOURCE_DIR}/bin/default/librpc/gen_ndr
  ${SAMBA_SOURCE_DIR}
  ${SAMBA_SOURCE_DIR}/include
  ${SAMBA_SOURCE_DIR}/include/public
  ${SAMBA_SOURCE_DIR}/lib/replace
  ${SAMBA_SOURCE_DIR}/dynconfig
  ${SAMBA_SOURCE_DIR}/source3
  ${SAMBA_SOURCE_DIR}/source3/include
  ${SAMBA_SOURCE_DIR}/source3/lib
  ${SAMBA_SOURCE_DIR}/source3/smbd
)

# occ/shm helper is POSIX-only; Samba -I paths shadow <time.h>/<signal.h>.
add_library(davix_occ OBJECT src/vfs_davix_occ.c)
set_property(TARGET davix_occ PROPERTY POSITION_INDEPENDENT_CODE ON)
target_include_directories(davix_occ PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(davix_occ PRIVATE _GNU_SOURCE=1)
target_compile_options(davix_occ PRIVATE -Wall -Wextra -Wno-unused-parameter -fPIC)

add_library(davix MODULE
  src/vfs_davix.c
  $<TARGET_OBJECTS:davix_occ>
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
  HAVE_CONFIG_H=1
  __STDC_WANT_LIB_EXT1__=1
  _GNU_SOURCE=1
  _XOPEN_SOURCE_EXTENDED=1
  _REENTRANT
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
install(FILES
  README.md
  LICENSE
  scripts/occ-sock.php
  scripts/occ-sock.sh
  DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/doc/vfs-davix
)
