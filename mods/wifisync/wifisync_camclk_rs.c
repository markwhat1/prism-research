/* WiFiSync: the camera clock unit over the resolver. See wifisync_camclk_rs.h. */
#include "wifisync_camclk_rs.h"

static uint32_t rs_clk_func(void *ctx, const char *name, uint32_t *addr, uint32_t *size) {
    const rs_image *img = (const rs_image *)ctx;
    rs_sym s;
    uint32_t rc, a;
    if (!img) return RS_E_ARG;
    if (img->type != RS_ET_DYN) return RS_E_TYPE;
    rc = rs_func(img, name, 0, 2u, &s);
    if (rc) return rc;
    a = img->bias + s.value;
    if (a < img->bias) return RS_E_BOUNDS;
    *addr = a;
    *size = s.size;
    return RS_OK;
}

static const uint8_t *rs_clk_bytes(void *ctx, uint32_t addr, uint32_t n) {
    const rs_image *img = (const rs_image *)ctx;
    uint32_t i;
    if (!img || !n) return 0;
    for (i = 0; i < img->nregions && i < RS_MAX_REGIONS; i++) {
        const rs_region *r = &img->region[i];
        if (addr >= r->addr && n <= r->len && addr - r->addr <= r->len - n && (r->flags & RS_R))
            return r->mem + (addr - r->addr);
    }
    return 0;
}

void ws_camclk_rs_lookup(const rs_image *img, ws_camclk_lookup *out) {
    if (!out) return;
    out->ctx = (void *)img;
    out->func = rs_clk_func;
    out->bytes = rs_clk_bytes;
}

uint32_t ws_camclk_rs_find(const rs_image *osal, uint32_t osal_rc,
                           const rs_image *backup, uint32_t backup_rc, ws_camclk_fns *out) {
    ws_camclk_lookup lo, lb;
    if (!out) return WS_CAMCLK_E_ARG;
    out->send = 0;
    out->sync = 0;
    out->lookup_why = 0;
    if (!osal || !backup) {
        out->why = WS_CAMCLK_E_NOT_FOUND;
        return out->why;
    }
    if (osal_rc != RS_OK || backup_rc != RS_OK) {
        out->lookup_why = osal_rc != RS_OK ? osal_rc : backup_rc;
        out->why = WS_CAMCLK_E_LOOKUP;
        return out->why;
    }
    ws_camclk_rs_lookup(osal, &lo);
    ws_camclk_rs_lookup(backup, &lb);
    return ws_camclk_find(&lo, &lb, out);
}
