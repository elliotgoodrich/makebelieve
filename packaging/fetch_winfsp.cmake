# Run by CPack before it creates each package. Downloads the WinFsp installer
# that winfsp.nsh embeds.
if(CPACK_GENERATOR STREQUAL "NSIS")
  file(DOWNLOAD "${CPACK_MAKEBELIEVE_WINFSP_URL}" "${CPACK_MAKEBELIEVE_WINFSP_MSI}"
    EXPECTED_HASH "${CPACK_MAKEBELIEVE_WINFSP_HASH}")
endif()
