vcpkg_download_distfile(ARCHIVE
    URLS "https://github.com/aoreshkov/libkamak/releases/download/v${VERSION}/libkamak-${VERSION}.tar.gz"
    FILENAME "libkamak-${VERSION}.tar.gz"
    SHA512 d47d00aead36a19bde38105d1c07e83e86d213deb156fe3df9e6d5fc37be4c8299f39b0cda0a06ad1fffa8774d129cabb3517d1fcd4646d9e6b48cb9bebb412f
)
vcpkg_extract_source_archive(SOURCE_PATH ARCHIVE "${ARCHIVE}")

vcpkg_check_features(OUT_FEATURE_OPTIONS FEATURE_OPTIONS
    FEATURES
        http-client KAMAK_WITH_CURL
)

vcpkg_cmake_configure(
    SOURCE_PATH "${SOURCE_PATH}"
    OPTIONS
        ${FEATURE_OPTIONS}
        -DKAMAK_USE_SYSTEM_YYJSON=ON
        -DKAMAK_BUILD_TESTS=OFF
        -DKAMAK_BUILD_EXAMPLES=OFF
)
vcpkg_cmake_install()
vcpkg_copy_pdbs()
vcpkg_cmake_config_fixup(PACKAGE_NAME kamak CONFIG_PATH lib/cmake/kamak)
vcpkg_fixup_pkgconfig()

file(REMOVE_RECURSE
    "${CURRENT_PACKAGES_DIR}/debug/include"
    "${CURRENT_PACKAGES_DIR}/debug/share"
    "${CURRENT_PACKAGES_DIR}/share/licenses"
)

file(INSTALL "${CMAKE_CURRENT_LIST_DIR}/usage" DESTINATION "${CURRENT_PACKAGES_DIR}/share/${PORT}")
# Monocypher is built into the library, with its symbols renamed to kamak__crypto_*.
vcpkg_install_copyright(FILE_LIST
    "${SOURCE_PATH}/LICENSE"
    "${SOURCE_PATH}/NOTICE"
    "${SOURCE_PATH}/third_party/monocypher/LICENCE.md"
)
