/* A loadable module with one identifiable export and no clang-c API. */
#if defined(_WIN32)
__declspec(dllexport)
#else
__attribute__((visibility("default")))
#endif
int ccg_dylib_probe(void)
{
    return 1;
}
