foreach(test IN ITEMS "${bridge}" "${thread_creation}")
    execute_process(COMMAND "${test}" COMMAND_ERROR_IS_FATAL ANY)
endforeach()
