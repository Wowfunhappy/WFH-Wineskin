/*
 * WINESKIN: a texture keeps its sampler object for reads that ignore sampler state.
 *
 * On macOS 10.9's NVIDIA OpenGL driver, a texture bound with another sampler
 * object than it was last bound with costs about 1 microsecond of CPU time and
 * stalls the GPU for about 6 at the next draw, whatever the samplers' state
 * (~/WineskinTests/perf/tools/drawcost2.c). wined3d binds the device's default
 * sampler for the shader instructions that read a resource without a sampler
 * (ld, ld2dms, ld_raw, ld_structured, resinfo, bufinfo, sampleinfo: texelFetch()
 * and textureSize() in GLSL), so a texture that one shader samples and another
 * loads changes sampler objects back and forth; in Ori and the Will of the Wisps
 * Unity's default textures do so some 400 times a frame.
 *
 * Those reads depend on a sampler object only through its sRGB decode setting,
 * on a depth texture its comparison mode, and on a texture of an integer
 * format its filters: a sampler that filters makes such a texture incomplete,
 * and texelFetch() gives zeroes. So where the default sampler is
 * to be bound with a texture, wined3d_sampler_gl_pair() returns the sampler
 * object the texture was last bound with when that one decodes sRGB the same
 * way, has the same base level and does no comparison, and not at all for an
 * integer format. The table is kept by
 * OpenGL texture name for one device, the first that binds a texture; a sampler
 * leaves it when it is destroyed, all of them when the device's contexts are.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include "wined3d_private.h"
#include "wined3d_gl.h"

WINE_DEFAULT_DEBUG_CHANNEL(d3d);

#define PAIR_NAMES 16384

/* written and read on the owner device's command stream thread only */
static struct wined3d_sampler_gl *paired[PAIR_NAMES];
static const struct wined3d_device *pair_owner;
static int pair_enabled = -1;

static bool sampler_pair_enabled(void)
{
    if (pair_enabled < 0)
    {
        const char *env = getenv("WINESKIN_NO_SAMPLER_PAIR"); /* =1 binds the default sampler as asked */

        pair_enabled = !env || *env == '0';
    }
    return pair_enabled;
}

struct wined3d_sampler_gl *wined3d_sampler_gl_pair(struct wined3d_sampler_gl *sampler_gl, GLuint name,
        bool integer, const struct wined3d_context_gl *context_gl)
{
    const struct wined3d_device *device = context_gl->c.device;
    struct wined3d_sampler_gl *last;

    if (!name || name >= PAIR_NAMES || integer || !sampler_gl || !sampler_pair_enabled())
        return sampler_gl;
    if (pair_owner != device)
    {
        if (pair_owner || InterlockedCompareExchangePointer((void **)&pair_owner, (void *)device, NULL))
            return sampler_gl;
    }

    if (&sampler_gl->s == device->default_sampler && (last = paired[name]) && last != sampler_gl
            && last->s.desc.srgb_decode == sampler_gl->s.desc.srgb_decode
            && last->s.desc.mip_base_level == sampler_gl->s.desc.mip_base_level
            && last->s.desc.reduction_mode != WINED3D_FILTER_REDUCTION_COMPARISON)
        return last;
    paired[name] = sampler_gl;
    return sampler_gl;
}

void wined3d_sampler_gl_unpair(const struct wined3d_sampler_gl *sampler_gl)
{
    unsigned int i;

    if (pair_owner != sampler_gl->s.device)
        return;
    for (i = 0; i < PAIR_NAMES; ++i)
    {
        if (paired[i] == sampler_gl)
            paired[i] = NULL;
    }
}

void wined3d_sampler_gl_unpair_device(const struct wined3d_device *device)
{
    if (pair_owner != device)
        return;
    memset(paired, 0, sizeof(paired));
    InterlockedExchangePointer((void **)&pair_owner, NULL);
}
