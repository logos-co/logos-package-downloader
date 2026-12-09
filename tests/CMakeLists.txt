# logos-package-downloader tests

add_executable(lgpd_tests
    test_downloader.cpp
    test_trust_anchors.cpp
)

if(TARGET GTest::gtest)
    target_link_libraries(lgpd_tests PRIVATE
        package_downloader_lib
        GTest::gtest
        GTest::gtest_main
    )
else()
    target_link_libraries(lgpd_tests PRIVATE
        package_downloader_lib
        gtest
        gtest_main
    )
endif()

# test_trust_anchors drives libcurl directly.
target_link_libraries(lgpd_tests PRIVATE CURL::libcurl)
if(LGPD_CA_BUNDLE)
    target_compile_definitions(lgpd_tests PRIVATE LGPD_TEST_HAS_CA_BUNDLE=1)
endif()

# Committed packages the tests read (see tests/fixtures/README.md).
target_compile_definitions(lgpd_tests PRIVATE
    LGPD_TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")

gtest_discover_tests(lgpd_tests)
