install(TARGETS makebelieve RUNTIME DESTINATION bin)
if(WIN32)
  install(TARGETS makebelievehook RUNTIME DESTINATION bin)
endif()

# The licenses of what is linked in that must accompany binaries.
set(doc_dir share/doc/makebelieve)
install(FILES "${PROJECT_SOURCE_DIR}/LICENSE" "${PROJECT_SOURCE_DIR}/DOCS.md"
  DESTINATION "${doc_dir}")
install(FILES "${xxhash_SOURCE_DIR}/LICENSE"
  DESTINATION "${doc_dir}" RENAME LICENSE.xxhash)
if(WIN32)
  install(FILES "${PROJECT_SOURCE_DIR}/thirdparty/detours/LICENSE.md"
    DESTINATION "${doc_dir}" RENAME LICENSE.detours.md)
endif()

set(CPACK_VERBATIM_VARIABLES ON)
set(CPACK_PACKAGE_VERSION "${MAKEBELIEVE_VERSION}")
set(CPACK_PACKAGE_VENDOR "Elliot Goodrich")
set(CPACK_PACKAGE_CONTACT "Elliot Goodrich")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "${PROJECT_DESCRIPTION}")
set(CPACK_PACKAGE_HOMEPAGE_URL "${PROJECT_HOMEPAGE_URL}")
set(CPACK_PACKAGE_INSTALL_DIRECTORY makebelieve)
set(CPACK_RESOURCE_FILE_LICENSE "${PROJECT_SOURCE_DIR}/LICENSE")

if(WIN32)
  set(CPACK_GENERATOR ZIP NSIS)

  # The installer wraps the license to fit its window, so join the lines of each
  # paragraph rather than have it wrapped twice.
  file(READ "${PROJECT_SOURCE_DIR}/LICENSE" license)
  string(REGEX REPLACE "([^\n])\n([^\n])" "\\1 \\2" license "${license}")
  set(CPACK_RESOURCE_FILE_LICENSE "${CMAKE_CURRENT_BINARY_DIR}/LICENSE.txt")
  file(WRITE "${CPACK_RESOURCE_FILE_LICENSE}" "${license}")

  # One entry in Add or Remove Programs whatever the version, so that installing
  # a new version finds and replaces the old one.
  set(CPACK_PACKAGE_INSTALL_REGISTRY_KEY makebelieve)
  set(CPACK_NSIS_ENABLE_UNINSTALL_BEFORE_INSTALL ON)
  # Offer to change PATH. CPack finds its template for that page here before its
  # own, which has no variable for which option is the default. This is a copy
  # that defaults to the PATH of all users, including in silent installs. The
  # installer runs elevated, so its current user may be another administrator.
  set(CPACK_NSIS_MODIFY_PATH ON)
  set(CPACK_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cpack")

  # WinFsp's license allows open source software to distribute its unmodified
  # installer.
  set(CPACK_MAKEBELIEVE_WINFSP_URL
    https://github.com/winfsp/winfsp/releases/download/v2.2/winfsp-2.2.26323.msi)
  set(CPACK_MAKEBELIEVE_WINFSP_HASH
    SHA256=36ce01f9eedbbe6842b7fb4bedc79d7d4f71983e8aceb6877b46a07b331c7e19)
  set(CPACK_MAKEBELIEVE_WINFSP_MSI "${CMAKE_CURRENT_BINARY_DIR}/winfsp.msi")
  set(CPACK_PRE_BUILD_SCRIPTS "${CMAKE_CURRENT_SOURCE_DIR}/fetch_winfsp.cmake")
  file(TO_NATIVE_PATH "${CPACK_MAKEBELIEVE_WINFSP_MSI}" winfsp_msi)
  file(TO_NATIVE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/winfsp.nsh" winfsp_nsh)
  set(CPACK_NSIS_EXTRA_INSTALL_COMMANDS
    "!define WINFSP_MSI \"${winfsp_msi}\"\n!include \"${winfsp_nsh}\"")
else()
  set(CPACK_GENERATOR TGZ DEB)
  set(CPACK_STRIP_FILES ON)
  set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON)
  # For fusermount3, which libfuse3 runs to mount without root.
  set(CPACK_DEBIAN_PACKAGE_DEPENDS fuse3)
  set(CPACK_DEBIAN_PACKAGE_SECTION devel)
  # Ubuntu needs an AppArmor profile to let makebelieve trace commands.
  set(CPACK_PRE_BUILD_SCRIPTS
    "${CMAKE_CURRENT_SOURCE_DIR}/install_apparmor_profile.cmake")
  set(CPACK_DEBIAN_PACKAGE_CONTROL_EXTRA
    "${CMAKE_CURRENT_SOURCE_DIR}/debian/postinst"
    "${CMAKE_CURRENT_SOURCE_DIR}/debian/conffiles")
  set(CPACK_DEBIAN_PACKAGE_CONTROL_STRICT_PERMISSION ON)
  # Debian sorts 1.0.0~rc1 before 1.0.0, but 1.0.0-rc1 after it.
  string(REPLACE "-" "~" CPACK_DEBIAN_PACKAGE_VERSION "${MAKEBELIEVE_VERSION}")
endif()
include(CPack)
