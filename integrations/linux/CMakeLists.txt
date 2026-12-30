# Desktop integration for Linux. Built from the main project:
#   cmake -S cpp -B build -DCODEC_ARCH=portable -DCODEC_BUILD_LINUX_DESKTOP=ON
#   cmake --build build && sudo cmake --install build --component desktop
# Packages: use DESTDIR, and run the three cache updates of install.sh in the package's install script.
include(GNUInstallDirs)
find_package(PkgConfig REQUIRED)
pkg_check_modules(GDK_PIXBUF REQUIRED IMPORTED_TARGET gdk-pixbuf-2.0)
pkg_get_variable(GDK_PIXBUF_LOADER_DIR gdk-pixbuf-2.0 gdk_pixbuf_moduledir)
set(GDK_PIXBUF_LOADER_DIR "${GDK_PIXBUF_LOADER_DIR}" CACHE PATH "Where gdk-pixbuf looks for loaders")

add_library(pixbufloader-uwu MODULE gdk-pixbuf-uwu.c $<TARGET_OBJECTS:codec_core> ${CAPI_SOURCES})
target_link_libraries(pixbufloader-uwu PRIVATE codec_options PkgConfig::GDK_PIXBUF)
set_target_properties(pixbufloader-uwu PROPERTIES PREFIX "lib" C_VISIBILITY_PRESET hidden
                      CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)

add_executable(uwu-thumbnailer uwu-thumbnailer.cpp $<TARGET_OBJECTS:codec_core> ${CAPI_SOURCES})
target_link_libraries(uwu-thumbnailer PRIVATE codec_options)

install(TARGETS pixbufloader-uwu LIBRARY DESTINATION "${GDK_PIXBUF_LOADER_DIR}" COMPONENT desktop)
install(TARGETS uwu-thumbnailer RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT desktop)
install(FILES uwu.thumbnailer DESTINATION ${CMAKE_INSTALL_DATADIR}/thumbnailers COMPONENT desktop)
install(FILES uwu-mime.xml DESTINATION ${CMAKE_INSTALL_DATADIR}/mime/packages RENAME uwu.xml COMPONENT desktop)
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/../../packaging/icon/uwu.svg
        DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/mimetypes RENAME image-x-uwu.svg COMPONENT desktop)

# Only for test_desktop.py: cmake --build build --target test_loader
add_executable(test_loader EXCLUDE_FROM_ALL test_loader.c)
target_link_libraries(test_loader PRIVATE PkgConfig::GDK_PIXBUF)
