# Apply the public build's Listen changes to the pinned source or a source override.
function(xsl_apply_transcribe_listen source_dir)
    find_package(Git REQUIRED)
    get_filename_component(parent "${source_dir}" DIRECTORY)
    set(command "${CMAKE_COMMAND}" -E env "GIT_CEILING_DIRECTORIES=${parent}" "${GIT_EXECUTABLE}" apply)
    set(audit "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/transcribe-listen-audit.patch")
    execute_process(COMMAND ${command} --check --reverse "${audit}"
        WORKING_DIRECTORY "${source_dir}" RESULT_VARIABLE applied ERROR_QUIET)
    if(applied EQUAL 0)
        return()
    endif()
    if(NOT EXISTS "${source_dir}/include/transcribe/listen.h")
        execute_process(COMMAND ${command} "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/transcribe-listen.patch"
            WORKING_DIRECTORY "${source_dir}" COMMAND_ERROR_IS_FATAL ANY)
    endif()
    execute_process(COMMAND ${command} "${audit}"
        WORKING_DIRECTORY "${source_dir}" COMMAND_ERROR_IS_FATAL ANY)
endfunction()
