if (NOT DEFINED QMLTYPES_FILE OR NOT EXISTS "${QMLTYPES_FILE}")
	message(FATAL_ERROR "qmltypes file not found: '${QMLTYPES_FILE}'")
endif()

file(READ "${QMLTYPES_FILE}" _content)

# PanelWindowInterface is QML_UNCREATABLE in C++ because backend plugins register
# the concrete PanelWindow at runtime. Drop `isCreatable: false` from its Component
# header so qmllint/qmlls treat PanelWindow as creatable.
string(REGEX REPLACE
	"(name: \"PanelWindowInterface\"[^\\{\\}]*\n)[ \t]+isCreatable: false\n"
	"\\1"
	_patched
	"${_content}"
)

if (NOT "${_patched}" STREQUAL "${_content}")
	file(WRITE "${QMLTYPES_FILE}" "${_patched}")
endif()
