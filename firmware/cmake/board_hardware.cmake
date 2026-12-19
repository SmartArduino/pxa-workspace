# Only generated ports consume board-port.json. Keep derived values in the build tree.
if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    idf_build_get_property(board_python PYTHON)
    set(board_tool "${CMAKE_CURRENT_LIST_DIR}/../../tools/boards/hardware.py")
    set(board_spec "${CMAKE_CURRENT_SOURCE_DIR}/board-port.json")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${board_spec}" "${board_tool}")
    execute_process(COMMAND "${board_python}" "${board_tool}" "${board_spec}" "${IDF_TARGET}"
        "${CMAKE_CURRENT_BINARY_DIR}/pxa_board_config.h" RESULT_VARIABLE board_result)
    if(NOT board_result EQUAL 0)
        message(FATAL_ERROR "Check the board hardware inventory with tools/board.sh check")
    endif()
    target_include_directories(${COMPONENT_LIB} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
endif()
