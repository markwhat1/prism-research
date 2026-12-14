/* WiFiSync: the camera clock unit (wifisync_camclk.[ch]) over the resolver
 * (wifisync_resolver.[ch]). The only file of the clock unit that knows the resolver's
 * types; built only together with it. */
#ifndef WIFISYNC_CAMCLK_RS_H
#define WIFISYNC_CAMCLK_RS_H

#include "wifisync_camclk.h"
#include "wifisync_resolver.h"

/* The mapped libosal_uipc.so, as the mod sees it in /proc/self/maps; the resolver
 * matches the path exactly. The library lives in nflasha15, which the camera mounts at
 * /usr: inside that image it is /lib/libosal_uipc.so (inode 22355), and the ILCE-6400
 * maps (E0261, tools/native_camera/mlv2/reference_layout_ilce6400.txt) show the same
 * inode as /usr/lib/libosal_uipc.so. The rootfs /lib has no copy and no link.
 * libbackup.so is the pin unit's mapping (WS_PIN_LIB_PATH, /usr/lib too). */
#define WS_CAMCLK_OSAL_PATH "/usr/lib/libosal_uipc.so"

/* A ws_camclk_lookup over `img`, opened with rs_elf_open(img, RS_ET_DYN). Names go
 * through rs_func (defined global STT_FUNC, Thumb bit, 2-aligned, in one readable
 * executable mapping); bytes are read only inside one readable mapping. */
void ws_camclk_rs_lookup(const rs_image *img, ws_camclk_lookup *out);

/* The two functions. *_rc is what building each image returned: not RS_OK gives
 * WS_CAMCLK_E_LOOKUP with that reason. An image of 0 gives WS_CAMCLK_E_NOT_FOUND.
 * Calls nothing on the camera. */
uint32_t ws_camclk_rs_find(const rs_image *osal, uint32_t osal_rc,
                           const rs_image *backup, uint32_t backup_rc, ws_camclk_fns *out);

#endif
