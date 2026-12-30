idf_component_register(SRCS "test_main.cpp" "test_yogalayout.c" "test_yogalayout_exception.cpp"
                       PRIV_INCLUDE_DIRS "."
                       PRIV_REQUIRES unity
                       WHOLE_ARCHIVE)
