/* The only place the version is set; the code, the Windows resource and the
   build scripts all read it from here. */
#define PF_VER_MAJOR 0
#define PF_VER_MINOR 4
#define PF_VER_PATCH 1

#define PF_STR_(x) #x
#define PF_STR(x) PF_STR_(x)
#define PF_VERSION_FULL PF_STR(PF_VER_MAJOR.PF_VER_MINOR.PF_VER_PATCH)
/* 0.4, 0.4.1: the patch number is left out when it is 0. */
#if PF_VER_PATCH
#define PF_VERSION PF_VERSION_FULL
#else
#define PF_VERSION PF_STR(PF_VER_MAJOR.PF_VER_MINOR)
#endif
#define PF_CAT_(a, b) a##b
#define PF_CAT(a, b) PF_CAT_(a, b)
#define PF_EXE_NAME "3DPlaneForge_v" PF_VERSION ".exe"
