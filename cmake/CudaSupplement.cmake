# Match the CUDA libraries used to link ggml-cuda. The GPU driver is provided by the system.
set(cuda_bin X-Speech-Listen/bin)
install(TARGETS ggml-cuda
    LIBRARY DESTINATION ${cuda_bin} COMPONENT xsl-cuda
    RUNTIME DESTINATION ${cuda_bin} COMPONENT xsl-cuda)

if(WIN32)
    foreach(runtime IN ITEMS cudart cublas cublasLt)
        find_file(xsl_cuda_runtime NAMES "${runtime}64_${CUDAToolkit_VERSION_MAJOR}.dll"
            HINTS "${CUDAToolkit_BIN_DIR}" "${CUDAToolkit_LIBRARY_ROOT}/bin"
            PATH_SUFFIXES x64
            NO_DEFAULT_PATH NO_CACHE REQUIRED)
        install(FILES "${xsl_cuda_runtime}" DESTINATION ${cuda_bin} COMPONENT xsl-cuda)
        unset(xsl_cuda_runtime)
    endforeach()
else()
    # A local RPATH also covers dependencies of the NVIDIA libraries.
    set_target_properties(ggml-cuda PROPERTIES INSTALL_RPATH "$ORIGIN")
    target_link_options(ggml-cuda PRIVATE "LINKER:--disable-new-dtags")
    foreach(runtime IN ITEMS cudart cublas cublasLt)
        get_target_property(cuda_library CUDA::${runtime} IMPORTED_LOCATION)
        if(NOT EXISTS "${cuda_library}" OR cuda_library MATCHES "/stubs/")
            message(FATAL_ERROR "The CUDA supplement needs the redistributable library for ${runtime}")
        endif()
        file(REAL_PATH "${cuda_library}" cuda_library)
        install(FILES "${cuda_library}" DESTINATION ${cuda_bin} COMPONENT xsl-cuda
            RENAME "lib${runtime}.so.${CUDAToolkit_VERSION_MAJOR}")
    endforeach()
endif()

install(FILES "${PROJECT_SOURCE_DIR}/assets/CUDA-NOTICES.md"
    DESTINATION licenses COMPONENT xsl-cuda)
