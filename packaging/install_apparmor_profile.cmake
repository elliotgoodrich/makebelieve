# Run by CPack once it has staged what to package. An install() rule cannot do
# this, as the profile goes outside the prefix and only in the .deb.
if(CPACK_GENERATOR STREQUAL DEB)
  configure_file("${CMAKE_CURRENT_LIST_DIR}/debian/makebelieve.apparmor"
    "${CPACK_TEMPORARY_DIRECTORY}/etc/apparmor.d/makebelieve"
    COPYONLY NO_SOURCE_PERMISSIONS)
endif()
