# PS Vita: libraries, eboot.bin and the VPK. Included by the root CMakeLists.
include("$ENV{VITASDK}/share/vita.cmake" REQUIRED)

set(CTR_VITA_TITLE_ID "CTRT00001")
string(REGEX MATCH "^[0-9]+\\.[0-9]+" CTR_VITA_SHORT "${CTR_PORT_VERSION}")
if(CTR_VITA_SHORT MATCHES "^([0-9])\\.([0-9])$")
    set(CTR_VITA_APP_VERSION "0${CMAKE_MATCH_1}.0${CMAKE_MATCH_2}")
else()
    set(CTR_VITA_APP_VERSION "00.01")
endif()

target_link_libraries(ctr_native
    SDL3::SDL3
    vitaGL
    vitashark
    SceShaccCgExt
    mathneon
    taihen_stub
    SceShaccCg_stub
    SceKernelDmacMgr_stub
    SceGxm_stub
    SceDisplay_stub
    SceCommonDialog_stub
    SceAppMgr_stub
    SceAppUtil_stub
    SceAudio_stub
    SceAudioIn_stub
    SceCtrl_stub
    SceTouch_stub
    SceMotion_stub
    SceHid_stub
    SceIme_stub
    SceNet_stub
    SceNetCtl_stub
    ScePower_stub
    SceRtc_stub
    SceSysmodule_stub
    pthread
    stdc++ # vitaGL's shader translator
    m
)

# vita-elf-create puts its own tables after the code and needs a few KB free before the data. The linker leaves what is
# left of 64 KB, sometimes nothing, so the data has a place of its own. The console loads both apart: it wastes no memory.
target_link_options(ctr_native PRIVATE -Wl,--section-start=.init_array=0x81400000)

vita_create_self(eboot.bin ctr_native UNSAFE)
vita_create_vpk(ctr3d.vpk ${CTR_VITA_TITLE_ID} eboot.bin
    VERSION ${CTR_VITA_APP_VERSION}
    NAME "CTR 3D"
)
