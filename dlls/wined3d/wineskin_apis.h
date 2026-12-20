/* WINESKIN: the graphics interfaces a wrapper offers its program, and which of them are offered when nothing is
 * set. The one place for these defaults: wined3d (wined3d_api_enabled()) and the launcher's configuration
 * window (WineskinSupport/wrapper/src/main.m) both read them here.
 *
 * Direct3D 10 and 11 are on, Direct3D 12 and Vulkan are off (the owner's choice, 12-19). Direct3D 9 and
 * older have no switch.
 *
 * Licensed under the GNU LGPL version 2.1 or (at your option) any later version. */
#ifndef __WINESKIN_APIS_H
#define __WINESKIN_APIS_H

#define WINESKIN_API_DEFAULT_DIRECTX10 1
#define WINESKIN_API_DEFAULT_DIRECTX11 1
#define WINESKIN_API_DEFAULT_DIRECTX12 0
#define WINESKIN_API_DEFAULT_VULKAN    0

#endif /* __WINESKIN_APIS_H */
