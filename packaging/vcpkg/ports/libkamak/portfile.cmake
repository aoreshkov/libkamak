vcpkg_download_distfile(ARCHIVE
    URLS "https://github.com/aoreshkov/libkamak/releases/download/v${VERSION}/libkamak-${VERSION}.tar.gz"
    FILENAME "libkamak-${VERSION}.tar.gz"
    SHA512 22f285eace26ffedaa08061ccff73be59c47fd6f7e79b094b0ec62c552dabe3ad692dd4968f2f0ae87a1feb9a458d2e21b58086735b4730376a7e9244cc8bda8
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
