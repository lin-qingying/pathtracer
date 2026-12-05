# Distributed under the OSI-approved BSD 3-Clause License.  See accompanying
# file LICENSE.rst or https://cmake.org/licensing for details.

cmake_minimum_required(VERSION ${CMAKE_VERSION}) # this file comes with cmake

# If CMAKE_DISABLE_SOURCE_CHANGES is set to true and the source directory is an
# existing directory in our source tree, calling file(MAKE_DIRECTORY) on it
# would cause a fatal error, even though it would be a no-op.
if(NOT EXISTS "D:/code/minecraft-pathtracer/native/build-release/_deps/shadermake-src/ShaderMake")
  file(MAKE_DIRECTORY "D:/code/minecraft-pathtracer/native/build-release/_deps/shadermake-src/ShaderMake")
endif()
file(MAKE_DIRECTORY
  "D:/code/minecraft-pathtracer/native/build-release/_deps/shadermake-build/build"
  "D:/code/minecraft-pathtracer/native/build-release/_deps/shadermake-build/ShaderMake-prefix"
  "D:/code/minecraft-pathtracer/native/build-release/_deps/shadermake-build/ShaderMake-prefix/tmp"
  "D:/code/minecraft-pathtracer/native/build-release/_deps/shadermake-build/ShaderMake-prefix/src/ShaderMake-stamp"
  "D:/code/minecraft-pathtracer/native/build-release/_deps/shadermake-build/ShaderMake-prefix/src"
  "D:/code/minecraft-pathtracer/native/build-release/_deps/shadermake-build/ShaderMake-prefix/src/ShaderMake-stamp"
)

set(configSubDirs )
foreach(subDir IN LISTS configSubDirs)
    file(MAKE_DIRECTORY "D:/code/minecraft-pathtracer/native/build-release/_deps/shadermake-build/ShaderMake-prefix/src/ShaderMake-stamp/${subDir}")
endforeach()
if(cfgdir)
  file(MAKE_DIRECTORY "D:/code/minecraft-pathtracer/native/build-release/_deps/shadermake-build/ShaderMake-prefix/src/ShaderMake-stamp${cfgdir}") # cfgdir has leading slash
endif()
