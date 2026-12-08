add_executable(focusgrab focusgrab.cpp)
target_link_libraries(focusgrab PRIVATE
	Qt::Quick Qt::WaylandClient Qt::WaylandClientPrivate Qt::Test
	wayland-client wlp-hyprland-focus-grab
	quickshell-hyprland-focus-grab quickshell-window quickshell-core quickshell-ui quickshell-io
)
add_test(NAME focusgrab WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}" COMMAND $<TARGET_FILE:focusgrab>)
