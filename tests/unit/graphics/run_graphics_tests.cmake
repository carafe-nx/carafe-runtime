foreach(test IN ITEMS "${native}" "${switch_model}")
    execute_process(COMMAND "${test}" COMMAND_ERROR_IS_FATAL ANY)
endforeach()
