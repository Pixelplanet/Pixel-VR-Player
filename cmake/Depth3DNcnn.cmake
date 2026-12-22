# ncnn for the 2D-to-3D depth worker (src/media/depth3d.cpp, videos and pictures): fetched at a pinned commit, cut down to
# what the ZipDepth model needs, linked statically. Included by CMakeLists.txt when
# PIXELVR_ENABLE_DEPTH3D is ON; provides the target `ncnn`.
#
# A layer the model has but the list below lacks makes ncnn refuse the model at load time ("layer X not
# exists or registered"); tools/depth3d/check_model.py runs the built binary on the model to catch that.

# The commit is what is fetched; the tag is only the name of that release.
set(PIXELVR_DEPTH3D_NCNN_TAG "20261020")
set(PIXELVR_DEPTH3D_NCNN_COMMIT "7e36d25cb153092ba87a60530455c7376fedf452" CACHE STRING
    "ncnn commit used by the depth3d feature (release ${PIXELVR_DEPTH3D_NCNN_TAG})")
option(PIXELVR_DEPTH3D_VULKAN
    "ncnn Vulkan compute for depth3d (PIXELVR_2D3D_GPU=1); adds glslang. The headset uses the CPU." OFF)

# Layers in the converted model (first column of the .param file).
set(PIXELVR_DEPTH3D_MODEL_LAYERS
    BatchNorm BinaryOp Concat Convolution ConvolutionDepthWise InnerProduct Input Interp MemoryData Pooling
    ReLU Sigmoid Split)
# The same weights converted before the conversion was pinned (another pnnx) have a Reduction instead of a
# global Pooling. Such a model in ~/.local/share/pixelvr/depth3d goes before the shipped one: keep it working.
set(PIXELVR_DEPTH3D_OLDER_MODEL_LAYERS Reduction)
# Layers ncnn creates by itself: Mat helpers (src/mat.cpp), fused activations (fused_activation.h) and
# the 1x1-input shortcut of Convolution. They are not looked up by name, a missing one would be a null
# pointer, so they stay in whether or not this model reaches them.
set(PIXELVR_DEPTH3D_HELPER_LAYERS
    Bias Cast Clip Crop Flatten HardSwish Mish Packing Padding Scale)

set(_ncnn_off
    NCNN_BUILD_TOOLS NCNN_BUILD_EXAMPLES NCNN_BUILD_BENCHMARK NCNN_BUILD_TESTS NCNN_INSTALL_SDK
    NCNN_SHARED_LIB NCNN_C_API NCNN_PLATFORM_API NCNN_BENCHMARK NCNN_SIMPLEOMP
    NCNN_PIXEL NCNN_PIXEL_ROTATE NCNN_PIXEL_AFFINE NCNN_PIXEL_DRAWING   # (the worker fills the Mat itself)
    NCNN_INT8 NCNN_WEIGHT_QUANT NCNN_BF16                               # (the model is fp16)
    # CPU variants of int8 / bf16 code; fp16 arithmetic (NCNN_ARM82) is what the headset runs.
    NCNN_ARM82DOT NCNN_ARM82FP16FML NCNN_ARM84BF16 NCNN_ARM84I8MM NCNN_ARM86SVE
    NCNN_AVX512 NCNN_AVXVNNI NCNN_AVXNECONVERT NCNN_XOP NCNN_FMA4)      # (x86: development only)
foreach(_opt IN LISTS _ncnn_off)
    set(${_opt} OFF CACHE BOOL "" FORCE)
endforeach()
# Validation stays on: it is what turns a damaged model file into an error instead of a crash.
foreach(_opt NCNN_OPENMP NCNN_THREADS NCNN_STDIO NCNN_STRING NCNN_VALIDATION NCNN_RUNTIME_CPU)
    set(${_opt} ON CACHE BOOL "" FORCE)
endforeach()
set(NCNN_VULKAN ${PIXELVR_DEPTH3D_VULKAN} CACHE BOOL "" FORCE)
set(NCNN_VERSION ${PIXELVR_DEPTH3D_NCNN_TAG})

# GCC's OpenMP runtime goes into the binary: SteamOS need not have libgomp.so.1. FindOpenMP keeps a
# library path that is already set. Without a libgomp.a (or with Clang) it stays a shared library.
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND NOT OpenMP_gomp_LIBRARY)
    execute_process(COMMAND "${CMAKE_CXX_COMPILER}" -print-file-name=libgomp.a
        OUTPUT_VARIABLE _gomp OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(IS_ABSOLUTE "${_gomp}" AND EXISTS "${_gomp}")
        set(OpenMP_gomp_LIBRARY "${_gomp}" CACHE FILEPATH "OpenMP runtime (static)" FORCE)
    else()
        message(WARNING "depth3d: no libgomp.a, the player will need libgomp.so.1 at run time")
    endif()
endif()

if(PIXELVR_DEPTH3D_VULKAN)
    set(_ncnn_submodules glslang)
else()
    set(_ncnn_submodules "")
endif()
FetchContent_Declare(ncnn
    GIT_REPOSITORY https://github.com/Tencent/ncnn.git
    GIT_TAG ${PIXELVR_DEPTH3D_NCNN_COMMIT}
    GIT_SHALLOW ON
    GIT_SUBMODULES "${_ncnn_submodules}")
FetchContent_GetProperties(ncnn)
if(NOT ncnn_POPULATED)
    FetchContent_Populate(ncnn)
endif()

# Every other layer off. The names come from ncnn's own list, so a new ncnn cannot add one unnoticed.
file(STRINGS "${ncnn_SOURCE_DIR}/src/CMakeLists.txt" _ncnn_layers REGEX "^ncnn_add_layer\\(")
set(_ncnn_known "")
foreach(_line IN LISTS _ncnn_layers)
    string(REGEX REPLACE "^ncnn_add_layer\\(([A-Za-z0-9_]+).*" "\\1" _layer "${_line}")
    list(APPEND _ncnn_known "${_layer}")
    string(TOLOWER "${_layer}" _name)
    if(_layer IN_LIST PIXELVR_DEPTH3D_MODEL_LAYERS OR _layer IN_LIST PIXELVR_DEPTH3D_OLDER_MODEL_LAYERS
       OR _layer IN_LIST PIXELVR_DEPTH3D_HELPER_LAYERS)
        set(WITH_LAYER_${_name} ON CACHE BOOL "" FORCE)
    else()
        set(WITH_LAYER_${_name} OFF CACHE BOOL "" FORCE)
    endif()
endforeach()
foreach(_layer IN LISTS PIXELVR_DEPTH3D_MODEL_LAYERS PIXELVR_DEPTH3D_OLDER_MODEL_LAYERS
                        PIXELVR_DEPTH3D_HELPER_LAYERS)
    if(NOT _layer IN_LIST _ncnn_known)
        message(FATAL_ERROR "depth3d: ncnn has no layer '${_layer}'")
    endif()
endforeach()

add_subdirectory("${ncnn_SOURCE_DIR}" "${ncnn_BINARY_DIR}" EXCLUDE_FROM_ALL)
if(NOT MSVC)
    # Release builds are RelWithDebInfo: no debug info (tens of MB) or warnings for third-party code.
    target_compile_options(ncnn PRIVATE -g0 -w)
endif()

find_package(OpenMP REQUIRED COMPONENTS CXX)
