add_library(orbital-shell-launchpad STATIC
    launchpad.cpp
    launchpad.h
    launchpad_model.cpp
    launchpad_model.h
)
target_link_libraries(orbital-shell-launchpad PUBLIC orbital-shell-dock)
