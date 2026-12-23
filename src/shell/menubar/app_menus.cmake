find_package(DotClients REQUIRED COMPONENTS accounts)

add_library(orbital-shell-app-menus STATIC
    src/shell/menubar/app_menus_model.cpp
    src/shell/menubar/app_menus_model.h
    src/shell/menubar/app_menus_view.cpp
    src/shell/menubar/app_menus_view.h
)
target_link_libraries(orbital-shell-app-menus PUBLIC orbital-shell orbital-shell-menubar
    orbital-shell-menubar-view Orbital::AccountsClient)
target_link_libraries(orbital-compositor PRIVATE orbital-shell-app-menus)
