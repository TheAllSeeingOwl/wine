/*
 * Wayland window handling
 *
 * Copyright 2020 Alexandros Frantzis for Collabora Ltd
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

#if 0
#pragma makedep unix
#endif

#include "config.h"

#include <assert.h>
#include <stdlib.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS

#include "waylanddrv.h"

#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(waylanddrv);


static int wayland_win_data_cmp_rb(const void *key,
                                   const struct rb_entry *entry)
{
    HWND key_hwnd = (HWND)key; /* cast to work around const */
    const struct wayland_win_data *entry_win_data =
        RB_ENTRY_VALUE(entry, const struct wayland_win_data, entry);

    if (key_hwnd < entry_win_data->hwnd) return -1;
    if (key_hwnd > entry_win_data->hwnd) return 1;
    return 0;
}

static pthread_mutex_t win_data_mutex = PTHREAD_MUTEX_INITIALIZER;
static struct rb_tree win_data_rb = { wayland_win_data_cmp_rb };

/***********************************************************************
 *           wayland_win_data_create
 *
 * Create a data window structure for an existing window.
 */
static struct wayland_win_data *wayland_win_data_create(HWND hwnd, const struct window_rects *rects)
{
    struct wayland_win_data *data;
    struct rb_entry *rb_entry;
    HWND parent;

    /* Don't create win data for desktop or HWND_MESSAGE windows. */
    if (!(parent = NtUserGetAncestor(hwnd, GA_PARENT))) return NULL;
    if (parent != NtUserGetDesktopWindow() && !NtUserGetAncestor(parent, GA_PARENT))
        return NULL;

    if (!(data = calloc(1, sizeof(*data)))) return NULL;

    data->hwnd = hwnd;
    data->rects = *rects;

    pthread_mutex_lock(&win_data_mutex);

    /* Check that another thread hasn't already created the wayland_win_data. */
    if ((rb_entry = rb_get(&win_data_rb, hwnd)))
    {
        free(data);
        return RB_ENTRY_VALUE(rb_entry, struct wayland_win_data, entry);
    }

    rb_put(&win_data_rb, hwnd, &data->entry);

    TRACE("hwnd=%p\n", data->hwnd);

    return data;
}

/***********************************************************************
 *           wayland_win_data_clear_xdg_parent
 *
 * The toplevel of the window is going away: the compositor forgets its parent
 * and gives its children to that parent. Called with the win_data lock held.
 */
static void wayland_win_data_clear_xdg_parent(struct wayland_win_data *data)
{
    struct wayland_win_data *other;

    RB_FOR_EACH_ENTRY(other, &win_data_rb, struct wayland_win_data, entry)
        if (other->xdg_parent == data->hwnd) other->xdg_parent = data->xdg_parent;
    data->xdg_parent = 0;
}

/***********************************************************************
 *           wayland_win_data_clear_popups
 *
 * The compositor requires that popups are gone before their parent, clear those
 * of a window whose surface is going to lose its role. Called with the win_data
 * lock held.
 */
void wayland_win_data_clear_popups(struct wayland_win_data *data)
{
    struct wayland_win_data *other;

    RB_FOR_EACH_ENTRY(other, &win_data_rb, struct wayland_win_data, entry)
    {
        if (other == data || !other->wayland_surface || !wayland_surface_is_popup(other->wayland_surface)) continue;
        if (other->wayland_surface->toplevel_hwnd != data->hwnd) continue;
        TRACE("hwnd=%p popup=%p\n", data->hwnd, other->hwnd);
        wayland_surface_close_popup(other->wayland_surface);
    }
}

/***********************************************************************
 *           wayland_win_data_destroy
 */
static void wayland_win_data_destroy(struct wayland_win_data *data)
{
    TRACE("hwnd=%p\n", data->hwnd);

    wayland_win_data_clear_popups(data);
    wayland_win_data_clear_xdg_parent(data);
    rb_remove(&win_data_rb, &data->entry);

    pthread_mutex_unlock(&win_data_mutex);

    if (data->wayland_surface) wayland_surface_destroy(data->wayland_surface);
    if (data->window_contents) wayland_shm_buffer_unref(data->window_contents);
    free(data);
}

/***********************************************************************
 *           wayland_win_data_get_nolock
 *
 * Return the data structure associated with a window. This function does
 * not lock the win_data_mutex, so it must be externally synchronized.
 */
struct wayland_win_data *wayland_win_data_get_nolock(HWND hwnd)
{
    struct rb_entry *rb_entry;

    if ((rb_entry = rb_get(&win_data_rb, hwnd)))
        return RB_ENTRY_VALUE(rb_entry, struct wayland_win_data, entry);

    return NULL;
}

/***********************************************************************
 *           wayland_win_data_get
 *
 * Lock and return the data structure associated with a window.
 */
struct wayland_win_data *wayland_win_data_get(HWND hwnd)
{
    struct wayland_win_data *data;

    pthread_mutex_lock(&win_data_mutex);
    if ((data = wayland_win_data_get_nolock(hwnd))) return data;
    pthread_mutex_unlock(&win_data_mutex);

    return NULL;
}

/***********************************************************************
 *           wayland_win_data_release
 *
 * Release the data returned by wayland_win_data_get.
 */
void wayland_win_data_release(struct wayland_win_data *data)
{
    assert(data);
    pthread_mutex_unlock(&win_data_mutex);
}

static void wayland_win_data_get_config(struct wayland_win_data *data,
                                        struct wayland_window_config *conf)
{
    enum wayland_surface_config_state window_state = 0;
    DWORD style;

    /* The window frame isn't part of the surface when the compositor draws it. */
    conf->rect = data->rects.visible;
    conf->client_rect = data->rects.client;
    style = NtUserGetWindowLongW(data->hwnd, GWL_STYLE);

    TRACE("window=%s style=%#x\n", wine_dbgstr_rect(&conf->rect), style);

    conf->minimized = !!(style & WS_MINIMIZE);

    /* The fullscreen state is implied by the window position and style. */
    if (data->is_fullscreen)
    {
        if ((style & WS_MAXIMIZE) && (style & WS_CAPTION) == WS_CAPTION)
            window_state |= WAYLAND_SURFACE_CONFIG_STATE_MAXIMIZED;
        else if (!(style & WS_MINIMIZE))
            window_state |= WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN;
    }
    else if (style & WS_MAXIMIZE)
    {
        window_state |= WAYLAND_SURFACE_CONFIG_STATE_MAXIMIZED;
    }

    conf->resizeable = data->resizeable;
    conf->state = window_state;
    conf->visible = (style & WS_VISIBLE) == WS_VISIBLE;
    conf->managed = data->managed;
    /* Keep asking after a refusal, so that the last reply always matches the last request. */
    conf->decorated = data->client_decorations || !EqualRect(&data->rects.window, &data->rects.visible);
}

static void reapply_cursor_clipping(void)
{
    RECT rect;
    UINT context = NtUserSetThreadDpiAwarenessContext(NTUSER_DPI_PER_MONITOR_AWARE);
    if (NtUserGetClipCursor(&rect )) NtUserClipCursor(&rect);
    NtUserSetThreadDpiAwarenessContext(context);
}

/* The toplevel that a surface belongs to. Called with the win_data lock held. */
static struct wayland_win_data *get_root_data(struct wayland_win_data *data)
{
    struct wayland_surface *surface;
    UINT depth;

    for (depth = 0; depth < 8 && data && (surface = data->wayland_surface); depth++)
    {
        if (surface->role != WAYLAND_SURFACE_ROLE_SUBSURFACE && surface->role != WAYLAND_SURFACE_ROLE_POPUP)
            return data;
        data = wayland_win_data_get_nolock(surface->toplevel_hwnd);
    }
    return NULL;
}

static struct wayland_surface *get_mapped_toplevel(struct wayland_win_data *data)
{
    struct wayland_surface *surface;

    if (!data || !(surface = data->wayland_surface)) return NULL;
    if (!wayland_surface_is_toplevel(surface) || !surface->content_width) return NULL;
    return surface;
}

/* Finds the surface that can be the parent of a popup. It has to be mapped, and it is always
 * a toplevel: the windows of nested menus don't depend on each other, but a popup would have
 * to go before the one that is its parent. Called with the win_data lock held. */
static struct wayland_surface *get_popup_parent(struct wayland_win_data *data, struct wayland_win_data *owner_data)
{
    struct wayland_win_data *root_data;

    if (xdg_wm_base_get_version(process_wayland.xdg_wm_base) < 3 || data->popup_refused) return NULL;
    if (IsRectEmpty(&data->rects.visible)) return NULL;
    if (!owner_data || !(root_data = get_root_data(owner_data)) || root_data == data) return NULL;
    return get_mapped_toplevel(root_data);
}

/* The surface of a window is going to be destroyed, detach the client surfaces that are
 * on it, so that they get attached to the new one. Called with the win_data lock held. */
static void wayland_win_data_detach_clients(struct wayland_win_data *data)
{
    struct wayland_win_data *other;

    RB_FOR_EACH_ENTRY(other, &win_data_rb, struct wayland_win_data, entry)
        if (other->client_surface && other->client_surface->toplevel == data->hwnd)
            wayland_client_surface_attach(other->client_surface, NULL);
}

static BOOL wayland_win_data_create_wayland_surface(struct wayland_win_data *data, struct wayland_surface *toplevel_surface,
                                                    struct wayland_surface *popup_parent)
{
    struct wayland_client_surface *client = data->client_surface;
    struct wayland_surface *surface;
    enum wayland_surface_role role;
    BOOL visible, had_role, had_contents = FALSE;
    DWORD exstyle = NtUserGetWindowLongW(data->hwnd, GWL_EXSTYLE);
    struct wl_region *input_region;

    TRACE("hwnd=%p\n", data->hwnd);

    visible = ((NtUserGetWindowLongW(data->hwnd, GWL_STYLE) & WS_VISIBLE) == WS_VISIBLE) &&
               (!(exstyle & WS_EX_LAYERED) || data->layered_attribs_set);

    if (!visible) role = WAYLAND_SURFACE_ROLE_NONE;
    else if (popup_parent) role = WAYLAND_SURFACE_ROLE_POPUP;
    else if (toplevel_surface) role = WAYLAND_SURFACE_ROLE_SUBSURFACE;
    /* Some toolkits show their popups as a single pixel, scaled by the DPI, before they give them a
     * size and position. As a toplevel they would show up and take the focus for a moment. */
    else if (!data->managed && data->rects.window.right - data->rects.window.left <= 8 &&
             data->rects.window.bottom - data->rects.window.top <= 8) role = WAYLAND_SURFACE_ROLE_NONE;
    else role = WAYLAND_SURFACE_ROLE_TOPLEVEL;

    /* The window is only painted again if it was hidden, but not by UpdateLayeredWindow. */
    if ((surface = data->wayland_surface)) had_contents = surface->content_width || surface->needs_expose;
    if (data->update_layered && data->window_contents) had_contents = TRUE;

    /* we can temporarily clear the role of a surface but cannot assign a different one after it's set */
    if (surface && role && surface->role && surface->role != role)
    {
        TRACE("hwnd=%p role %u -> %u\n", data->hwnd, surface->role, role);
        wayland_win_data_clear_popups(data);
        wayland_win_data_detach_clients(data);
        wayland_surface_destroy(data->wayland_surface);
        data->wayland_surface = NULL;
    }

    if (!(surface = data->wayland_surface) && !(surface = wayland_surface_create(data->hwnd))) return FALSE;

    /* Pass through mouse events for layered, transparent windows, to match
     * Windows behavior. */
    input_region = ((exstyle & WS_EX_TRANSPARENT) && (exstyle & WS_EX_LAYERED)) ?
                   wl_compositor_create_region(process_wayland.wl_compositor) :
                   NULL;
    wl_surface_set_input_region(surface->wl_surface, input_region);
    if (input_region) wl_region_destroy(input_region);

    /* The role setup and the client surface position depend on the window config. */
    wayland_win_data_get_config(data, &surface->window);

    /* If the window is a visible toplevel make it a wayland
     * xdg_toplevel. Otherwise keep it role-less to avoid polluting the
     * compositor with empty xdg_toplevels. */
    switch (role)
    {
    case WAYLAND_SURFACE_ROLE_NONE:
        wayland_win_data_clear_popups(data);
        wayland_surface_clear_role(surface);
        data->popup_refused = FALSE;
        break;
    case WAYLAND_SURFACE_ROLE_TOPLEVEL:
        wayland_surface_make_toplevel(surface);
        wayland_surface_update_decoration(surface);
        break;
    case WAYLAND_SURFACE_ROLE_SUBSURFACE:
        had_role = surface->wl_subsurface && surface->toplevel_hwnd == toplevel_surface->hwnd;
        wayland_surface_make_subsurface(surface, toplevel_surface);
        if (!had_role) surface->needs_expose = had_contents;
        break;
    case WAYLAND_SURFACE_ROLE_POPUP:
        had_role = surface->xdg_popup && surface->toplevel_hwnd == popup_parent->hwnd;
        wayland_surface_make_popup(surface, popup_parent);
        if (!had_role) surface->needs_expose = had_contents;
        break;
    }

    if (visible && client) wayland_client_surface_attach(client, data->hwnd);

    /* Size/position changes affect the effective pointer constraint, so update
     * it as needed. */
    if (data->hwnd == NtUserGetForegroundWindow()) reapply_cursor_clipping();

    TRACE("hwnd=%p surface=%p=>%p\n", data->hwnd, data->wayland_surface, surface);
    data->wayland_surface = surface;
    return TRUE;
}

static void wayland_surface_update_state_toplevel(struct wayland_surface *surface)
{
    BOOL processing_config = surface->processing.serial &&
                             !surface->processing.processed;

    TRACE("hwnd=%p window_state=%#x %s->state=%#x\n",
          surface->hwnd, surface->window.state,
          processing_config ? "processing" : "current",
          processing_config ? surface->processing.state : surface->current.state);

    /* If we are not processing a compositor requested config, use the
     * window state to determine and update the Wayland state. */
    if (!processing_config)
    {
         /* First do all state unsettings, before setting new state. Some
          * Wayland compositors misbehave if the order is reversed. */
        if (!(surface->window.state & WAYLAND_SURFACE_CONFIG_STATE_MAXIMIZED) &&
            (surface->current.state & WAYLAND_SURFACE_CONFIG_STATE_MAXIMIZED) &&
            !surface->window.minimized)
        {
            xdg_toplevel_unset_maximized(surface->xdg_toplevel);
        }
        if (!(surface->window.state & WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN) &&
            (surface->current.state & WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN) &&
            !surface->window.minimized)
        {
            xdg_toplevel_unset_fullscreen(surface->xdg_toplevel);
        }

        if ((surface->window.state & WAYLAND_SURFACE_CONFIG_STATE_MAXIMIZED) &&
           !(surface->current.state & WAYLAND_SURFACE_CONFIG_STATE_MAXIMIZED))
        {
            xdg_toplevel_set_maximized(surface->xdg_toplevel);
        }
        if ((surface->window.state & WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN) &&
           !(surface->current.state & WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN))
        {
            xdg_toplevel_set_fullscreen(surface->xdg_toplevel, NULL);
        }
        if (surface->window.minimized)
        {
            xdg_toplevel_set_minimized(surface->xdg_toplevel);
        }
    }
    else
    {
        surface->processing.processed = TRUE;
    }
}

static void wayland_win_data_update_wayland_state(struct wayland_win_data *data)
{
    struct wayland_surface *surface = data->wayland_surface;
    struct wayland_win_data *parent_data;

    switch (surface->role)
    {
    case WAYLAND_SURFACE_ROLE_NONE:
        break;
    case WAYLAND_SURFACE_ROLE_TOPLEVEL:
        if (!surface->xdg_surface) break; /* surface role has been cleared */
        wayland_surface_update_state_toplevel(surface);
        break;
    case WAYLAND_SURFACE_ROLE_SUBSURFACE:
        TRACE("hwnd=%p subsurface parent=%p\n", surface->hwnd, surface->toplevel_hwnd);
        /* Although subsurfaces don't have a dedicated surface config mechanism,
         * we use the config fields to mark them as updated. */
        surface->processing.serial = 1;
        surface->processing.processed = TRUE;
        /* Apps don't repaint windows that they only move, or that are off screen. */
        if (surface->content_width) wayland_surface_reconfigure(surface);
        break;
    case WAYLAND_SURFACE_ROLE_POPUP:
        if ((parent_data = wayland_win_data_get_nolock(surface->toplevel_hwnd)) && parent_data->wayland_surface)
            wayland_surface_update_popup_position(surface, parent_data->wayland_surface);
        if (surface->content_width) wayland_surface_reconfigure(surface);
        break;
    }

    wl_display_flush(process_wayland.wl_display);
}

/***********************************************************************
 *           wayland_set_toplevel_scale
 *
 * Sets the scale of a toplevel and of everything that is shown as part of it. With
 * keep_size the size on the screen stays the same, and the window is resized for it if
 * the compositor insists on it.
 */
static void wayland_set_toplevel_scale(HWND hwnd, double scale, BOOL keep_size)
{
    struct wayland_client_surface *client;
    struct wayland_win_data *data, *other;
    struct wayland_surface *surface;
    UINT i, count = 0;
    HWND *list;

    if (!(data = wayland_win_data_get(hwnd))) return;
    if (!(surface = data->wayland_surface) || !wayland_surface_is_toplevel(surface))
    {
        wayland_win_data_release(data);
        return;
    }
    if (surface->window.scale == scale)
    {
        wayland_win_data_release(data);
        return;
    }

    if (keep_size && !surface->rescale_width)
        wayland_surface_coords_from_window(surface, surface->window.rect.right - surface->window.rect.left,
                                           surface->window.rect.bottom - surface->window.rect.top,
                                           &surface->rescale_width, &surface->rescale_height);

    RB_FOR_EACH_ENTRY(other, &win_data_rb, struct wayland_win_data, entry) count++;
    list = malloc(count * sizeof(*list));
    count = 0;

    /* The positions depend on the scale of the parent, set all of them first. */
    RB_FOR_EACH_ENTRY(other, &win_data_rb, struct wayland_win_data, entry)
    {
        if (!(surface = other->wayland_surface) || get_root_data(other) != data) continue;
        surface->window.scale = scale;
        if (list) list[count++] = other->hwnd;
    }

    RB_FOR_EACH_ENTRY(other, &win_data_rb, struct wayland_win_data, entry)
    {
        struct wayland_win_data *client_data;

        /* reattach the client surface as its rect has changed */
        if ((client = other->client_surface) && client->toplevel &&
            (client_data = wayland_win_data_get_nolock(client->toplevel)) && get_root_data(client_data) == data)
            wayland_client_surface_attach(client, client->toplevel);

        if (other == data || !(surface = other->wayland_surface) || get_root_data(other) != data) continue;
        wayland_win_data_update_wayland_state(other);
        if (surface->content_width) wl_surface_commit(surface->wl_surface);
    }

    wayland_win_data_release(data);

    if (keep_size) NtUserPostMessage(hwnd, WM_WAYLAND_CONFIGURE, 0, 0);
    for (i = 0; i < count; i++) NtUserExposeWindowSurface(list[i], 0, NULL, 0);
    free(list);
}

/***********************************************************************
 *           wayland_toplevel_preferred_scale
 *
 * The compositor told the scale of a toplevel.
 */
void wayland_toplevel_preferred_scale(HWND hwnd, double scale)
{
    static const UINT strict = WAYLAND_SURFACE_CONFIG_STATE_MAXIMIZED | WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN;
    DWORD style = NtUserGetWindowLongW(hwnd, GWL_STYLE);
    struct wayland_win_data *data;
    struct wayland_surface *surface;
    BOOL keep = FALSE;

    if (!(data = wayland_win_data_get(hwnd))) return;
    if ((surface = data->wayland_surface) && wayland_surface_is_toplevel(surface))
    {
        surface->preferred_scale = scale;
        if (surface->scale_guessed)
        {
            surface->scale_guessed = FALSE;
            if (surface->content_width && surface->window.scale != scale) surface->scale_guess_wrong = TRUE;
        }
        /* An application doesn't expect that a window which can't be resized gets another size, its
         * contents would be cut off. Leave the scaling to the compositor then. */
        else if (!(style & WS_THICKFRAME))
        {
            if ((surface->current.state | surface->window.state) & strict)
            {
                if (!surface->normal_scale) surface->normal_scale = surface->window.scale;
            }
            else keep = surface->current.state == WAYLAND_SURFACE_CONFIG_STATE_TILED;
        }
    }
    wayland_win_data_release(data);

    if (!keep) wayland_set_toplevel_scale(hwnd, scale, TRUE);
}

/***********************************************************************
 *           wayland_surface_get_state_scale
 *
 * Returns the scale that a toplevel should have in a state, or 0 if it's the current one.
 */
static double wayland_surface_get_state_scale(struct wayland_surface *surface, UINT state, DWORD style)
{
    double scale = 0.0;

    /* These have the size of the monitor, which is only right in its scale. */
    if (state & (WAYLAND_SURFACE_CONFIG_STATE_MAXIMIZED | WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN))
    {
        scale = surface->preferred_scale;
        if (scale && scale != surface->window.scale && !surface->normal_scale)
            surface->normal_scale = surface->window.scale;
    }
    else if (state && surface->normal_scale)
    {
        scale = (style & WS_THICKFRAME) ? surface->preferred_scale : surface->normal_scale;
        surface->normal_scale = 0.0;
    }
    return scale == surface->window.scale ? 0.0 : scale;
}

static BOOL is_managed(HWND hwnd)
{
    struct wayland_win_data *data = wayland_win_data_get(hwnd);
    BOOL ret = data && data->managed;
    if (data) wayland_win_data_release(data);
    return ret;
}

static HWND *build_hwnd_list(void)
{
    NTSTATUS status;
    HWND *list;
    ULONG count = 128;

    for (;;)
    {
        if (!(list = malloc(count * sizeof(*list)))) return NULL;
        status = NtUserBuildHwndList(0, 0, 0, 0, 0, count, list, &count);
        if (!status) return list;
        free(list);
        if (status != STATUS_BUFFER_TOO_SMALL) return NULL;
    }
}

static BOOL has_owned_popups(HWND hwnd)
{
    HWND *list;
    UINT i;
    BOOL ret = FALSE;

    if (!(list = build_hwnd_list())) return FALSE;

    for (i = 0; list[i] != HWND_BOTTOM; i++)
    {
        if (list[i] == hwnd) break;  /* popups are always above owner */
        if (NtUserGetWindowRelative(list[i], GW_OWNER) != hwnd) continue;
        if ((ret = is_managed(list[i]))) break;
    }

    free(list);
    return ret;
}

#define MAX_OWNERS 8

/* The owner of a window and the owners of that one in turn, nearest first.
 * Must be called without the win_data lock. */
static UINT get_window_owners(HWND hwnd, HWND owners[MAX_OWNERS])
{
    UINT count = 0;

    while (count < MAX_OWNERS && (hwnd = NtUserGetWindowRelative(hwnd, GW_OWNER))) owners[count++] = hwnd;
    return count;
}

/***********************************************************************
 *           wayland_win_data_update_xdg_parent
 *
 * Tell the compositor which toplevel a managed window belongs to, so that it
 * keeps the window above its owner: the nearest owner that is mapped, as only
 * a mapped toplevel can have children. Called with the win_data lock held, with
 * owners read before taking it. Returns TRUE if the parents of other windows
 * have to be looked at again.
 */
static BOOL wayland_win_data_update_xdg_parent(struct wayland_win_data *data, const HWND *owners, UINT count)
{
    struct wayland_surface *surface = data->wayland_surface, *parent_surface = NULL;
    struct wayland_win_data *parent_data = NULL, *ancestor;
    HWND hwnd, parent = 0;
    BOOL stale = FALSE;
    UINT i;

    if (!surface || !wayland_surface_is_toplevel(surface)) return FALSE;

    for (i = 0; i < count && !parent_surface; i++)
    {
        parent_data = wayland_win_data_get_nolock(owners[i]);
        if ((parent_surface = get_mapped_toplevel(parent_data))) parent = owners[i];
    }
    if (!parent && !data->xdg_parent) return FALSE;

    /* A parent that is a descendant of its child is a protocol error. The owner of
     * a window can change without the driver being told, so a window on the way up
     * may still have this one as its parent for the compositor. */
    for (hwnd = parent, i = 0; hwnd && (ancestor = wayland_win_data_get_nolock(hwnd)); hwnd = ancestor->xdg_parent)
    {
        if (ancestor->xdg_parent != data->hwnd && ++i < 64) continue;
        TRACE("hwnd=%p dropping parent %p of %p\n", data->hwnd, ancestor->xdg_parent, hwnd);
        if (ancestor->wayland_surface && wayland_surface_is_toplevel(ancestor->wayland_surface))
            xdg_toplevel_set_parent(ancestor->wayland_surface->xdg_toplevel, NULL);
        ancestor->xdg_parent = 0;
        stale = TRUE;
        break;
    }

    TRACE("hwnd=%p parent %p -> %p\n", data->hwnd, data->xdg_parent, parent);
    xdg_toplevel_set_parent(surface->xdg_toplevel, parent_surface ? parent_surface->xdg_toplevel : NULL);
    data->xdg_parent = parent;
    return stale;
}

/***********************************************************************
 *           wayland_update_xdg_parents
 *
 * Set the parents of all managed windows of the process again: a toplevel
 * was mapped and can have children now, or one went away.
 */
static void wayland_update_xdg_parents(void)
{
    HWND *list, (*owners)[MAX_OWNERS];
    struct wayland_win_data *data;
    UINT i, pass, count = 0, *owner_count;
    BOOL again = TRUE;
    DWORD pid;

    if (!(list = build_hwnd_list())) return;
    while (list[count] != HWND_BOTTOM) count++;
    owners = malloc(count * sizeof(*owners));
    owner_count = calloc(count, sizeof(*owner_count));

    if (owners && owner_count)
    {
        for (i = 0; i < count; i++)
        {
            if (!NtUserGetWindowThread(list[i], &pid) || pid != GetCurrentProcessId()) continue;
            owner_count[i] = get_window_owners(list[i], owners[i]);
        }

        pthread_mutex_lock(&win_data_mutex);
        for (pass = 0; again && pass < 2; pass++)
        {
            again = FALSE;
            for (i = 0; i < count; i++)
            {
                if (!(data = wayland_win_data_get_nolock(list[i])) || !data->managed) continue;
                again |= wayland_win_data_update_xdg_parent(data, owners[i], owner_count[i]);
            }
        }
        pthread_mutex_unlock(&win_data_mutex);
        wl_display_flush(process_wayland.wl_display);
    }

    free(owner_count);
    free(owners);
    free(list);
}

static inline HWND get_active_window(void)
{
    GUITHREADINFO info;
    info.cbSize = sizeof(info);
    return NtUserGetGUIThreadInfo(GetCurrentThreadId(), &info) ? info.hwndActive : 0;
}

/* Finds the window that a popup without an owner belongs to: the topmost toplevel
 * of this process that it touches, or the one of a popup that it touches.
 *
 * win32u only looks at the pixel next to the top left corner of the popup. It
 * doesn't see the frame that the compositor draws there, and may find a drop
 * shadow window that isn't shown yet. */
static HWND find_adjacent_toplevel(HWND hwnd, const RECT *rect)
{
    RECT area = *rect, tmp;
    struct wayland_win_data *data, *root;
    HWND *list, ret = 0;
    UINT i;

    if (!(list = build_hwnd_list())) return 0;

    InflateRect(&area, 1, 1);
    for (i = 0; !ret && list[i] != HWND_BOTTOM; i++)
    {
        if (list[i] == hwnd || !(data = wayland_win_data_get(list[i]))) continue;
        /* Only return real toplevels, so that popups can't become parents of each other. */
        if (data->wayland_surface && intersect_rect(&tmp, &area, &data->rects.window) && (root = get_root_data(data)) &&
            root->hwnd != hwnd && root->managed && wayland_surface_is_toplevel(root->wayland_surface))
            ret = root->hwnd;
        wayland_win_data_release(data);
    }

    free(list);
    return ret;
}

/* Whether a window is above the toplevel that another window belongs to. Drop shadow windows
 * of a toplevel are below it, they aren't popups. */
static BOOL is_above_toplevel(HWND hwnd, HWND other)
{
    struct wayland_win_data *data, *root;
    HWND *list, toplevel = 0;
    BOOL ret = FALSE;
    UINT i;

    if (!(data = wayland_win_data_get(other))) return FALSE;
    if ((root = get_root_data(data))) toplevel = root->hwnd;
    wayland_win_data_release(data);

    if (!toplevel || toplevel == hwnd || !(list = build_hwnd_list())) return FALSE;
    for (i = 0; list[i] != HWND_BOTTOM && list[i] != toplevel; i++)
        if ((ret = list[i] == hwnd)) break;
    free(list);
    return ret;
}

static void update_window_role(HWND hwnd)
{
    NtUserSetWindowPos(hwnd, 0, 0, 0, 0, 0, SWP_NOSIZE | SWP_NOMOVE | SWP_NOZORDER | SWP_NOOWNERZORDER |
                       SWP_NOACTIVATE | SWP_NOREDRAW | SWP_NOSENDCHANGING | SWP_ASYNCWINDOWPOS);
}

/***********************************************************************
 *           wayland_update_popups
 *
 * A toplevel was mapped: only now its popups can be created, and those that went
 * away with it can come back. Or it got the focus: try again to show the popups that
 * the compositor closed.
 */
static void wayland_update_popups(HWND hwnd, BOOL mapped)
{
    struct wayland_win_data *data;
    struct wayland_surface *surface;
    HWND *list;
    UINT i;
    BOOL update;

    if (!(list = build_hwnd_list())) return;

    for (i = 0; list[i] != HWND_BOTTOM; i++)
    {
        if (!(data = wayland_win_data_get(list[i]))) continue;
        surface = data->wayland_surface;
        update = surface && surface->window.visible &&
                 ((surface->role == WAYLAND_SURFACE_ROLE_POPUP && !surface->xdg_popup) ||
                  (surface->role == WAYLAND_SURFACE_ROLE_SUBSURFACE && surface->toplevel_hwnd == hwnd &&
                   (mapped || data->popup_refused)));
        if (update) data->popup_refused = FALSE;
        wayland_win_data_release(data);

        if (update) update_window_role(list[i]);
    }

    free(list);
}

static BOOL has_surface_role(HWND hwnd)
{
    struct wayland_win_data *data = wayland_win_data_get(hwnd);
    BOOL ret = data && data->wayland_surface && data->wayland_surface->role;
    if (data) wayland_win_data_release(data);
    return ret;
}

/* Whether a window is shown as part of a toplevel. */
static BOOL is_shown_popup(HWND hwnd)
{
    struct wayland_win_data *data;
    struct wayland_surface *surface;
    BOOL ret;

    if (!(data = wayland_win_data_get(hwnd))) return FALSE;
    ret = !data->managed && (surface = data->wayland_surface) && surface->window.visible &&
          (surface->role == WAYLAND_SURFACE_ROLE_SUBSURFACE || surface->role == WAYLAND_SURFACE_ROLE_POPUP);
    wayland_win_data_release(data);
    return ret;
}

/***********************************************************************
 *		is_window_managed
 *
 * Check if a given window should be managed
 */
static BOOL is_window_managed(HWND hwnd, UINT swp_flags, BOOL fullscreen)
{
    DWORD style, ex_style;

    /* child windows are not managed */
    style = NtUserGetWindowLongW(hwnd, GWL_STYLE);
    if ((style & (WS_CHILD|WS_POPUP)) == WS_CHILD) return FALSE;
    /* activated windows are managed, but a menu doesn't become a separate
     * window because it is activated when an item is clicked (JUCE) */
    if (!(swp_flags & (SWP_NOACTIVATE|SWP_HIDEWINDOW)) || hwnd == get_active_window())
    {
        if (!is_shown_popup(hwnd)) return TRUE;
    }
    /* windows with caption are managed */
    if ((style & WS_CAPTION) == WS_CAPTION) return TRUE;
    /* windows with thick frame are managed */
    if (style & WS_THICKFRAME) return TRUE;
    if (style & WS_POPUP)
    {
        /* popup with sysmenu == caption are managed, except tool windows shown without activation:
         * JUCE up to 8.0.1 gives every window without a title bar WS_SYSMENU, also its menus,
         * tooltips and drop shadows. Those need the position that only popups and subsurfaces have. */
        if ((style & WS_SYSMENU) && !(NtUserGetWindowLongW(hwnd, GWL_EXSTYLE) & WS_EX_TOOLWINDOW)) return TRUE;
        /* full-screen popup windows are managed */
        if (fullscreen) return TRUE;
    }
    /* application windows are managed */
    ex_style = NtUserGetWindowLongW(hwnd, GWL_EXSTYLE);
    if (ex_style & WS_EX_APPWINDOW) return TRUE;
    /* windows that own popups are managed */
    if (has_owned_popups(hwnd)) return TRUE;
    /* default: not managed */
    return FALSE;
}

/***********************************************************************
 *           WAYLAND_DestroyWindow
 */
void WAYLAND_DestroyWindow(HWND hwnd)
{
    struct wayland_win_data *data;

    TRACE("%p\n", hwnd);

    if (!(data = wayland_win_data_get(hwnd))) return;
    wayland_win_data_destroy(data);
}

/***********************************************************************
 *           WAYLAND_GetWindowStyleMasks
 *
 * Returns the styles of the window frame parts that the compositor draws.
 */
BOOL WAYLAND_GetWindowStyleMasks(HWND hwnd, UINT style, UINT ex_style, UINT *style_mask, UINT *ex_style_mask)
{
    struct wayland_win_data *data;
    BOOL client_decorations;

    *style_mask = *ex_style_mask = 0;

    if (!process_wayland.zxdg_decoration_manager_v1) return TRUE;
    if (ex_style & WS_EX_LAYERED) return TRUE;
    /* Only windows that are always managed, see is_window_managed(). */
    if ((style & WS_CAPTION) != WS_CAPTION && !(style & WS_THICKFRAME)) return TRUE;

    if ((data = wayland_win_data_get(hwnd)))
    {
        client_decorations = data->client_decorations;
        wayland_win_data_release(data);
        if (client_decorations) return TRUE;
    }

    *style_mask = WS_DLGFRAME | WS_THICKFRAME;
    *ex_style_mask = WS_EX_DLGMODALFRAME;
    if ((style & WS_CAPTION) == WS_CAPTION)
    {
        *style_mask |= WS_CAPTION;
        *ex_style_mask |= WS_EX_TOOLWINDOW;
    }
    return TRUE;
}

/***********************************************************************
 *           WAYLAND_WindowPosChanging
 */
BOOL WAYLAND_WindowPosChanging(HWND hwnd, UINT swp_flags, BOOL shaped, const struct window_rects *rects)
{
    struct wayland_win_data *data = wayland_win_data_get(hwnd);

    TRACE("hwnd %p, swp_flags %04x, shaped %u, rects %s\n", hwnd, swp_flags, shaped, debugstr_window_rects(rects));

    if (!data && !(data = wayland_win_data_create(hwnd, rects))) return FALSE;

    wayland_win_data_release(data);

    return TRUE;
}

/***********************************************************************
 *           WAYLAND_WindowPosChanged
 */
void WAYLAND_WindowPosChanged(HWND hwnd, HWND insert_after, HWND owner_hint, UINT swp_flags,
                              const struct window_rects *new_rects, struct window_surface *surface)
{
    HWND parent, toplevel = NtUserGetAncestor(hwnd, GA_ROOT);
    struct wayland_surface *toplevel_surface, *popup_parent = NULL;
    struct wayland_client_surface *client;
    struct wayland_win_data *data, *toplevel_data;
    BOOL managed, fullscreen = swp_flags & WINE_SWP_FULLSCREEN;
    BOOL had_toplevel, update_parents = FALSE, above = FALSE, expose = FALSE;
    HWND owners[MAX_OWNERS];
    UINT owner_count = 0;
    double scale = 0.0;

    TRACE("hwnd %p new_rects %s after %p flags %08x\n", hwnd, debugstr_window_rects(new_rects), insert_after, swp_flags);

    /* Get the managed state with win_data unlocked, as is_window_managed
     * may need to query win_data information about other HWNDs and thus
     * acquire the lock itself internally. */
    if (!(managed = is_window_managed(hwnd, swp_flags, fullscreen)) && surface)
    {
        toplevel = owner_hint;
        if (!has_surface_role(toplevel) && (parent = find_adjacent_toplevel(hwnd, &new_rects->window)))
            toplevel = parent;
        above = toplevel && is_above_toplevel(hwnd, toplevel);
    }
    if (managed) owner_count = get_window_owners(hwnd, owners);

    if (!(data = wayland_win_data_get(hwnd))) return;
    had_toplevel = data->wayland_surface && wayland_surface_is_toplevel(data->wayland_surface);
    toplevel_data = toplevel && toplevel != hwnd ? wayland_win_data_get_nolock(toplevel) : NULL;
    toplevel_surface = toplevel_data ? toplevel_data->wayland_surface : NULL;
    /* A closed popup can't have subsurfaces. */
    if (toplevel_surface && toplevel_surface->role == WAYLAND_SURFACE_ROLE_POPUP && !toplevel_surface->xdg_popup)
    {
        toplevel_data = get_root_data(toplevel_data);
        toplevel_surface = toplevel_data && toplevel_data != data ? toplevel_data->wayland_surface : NULL;
    }

    data->rects = *new_rects;
    data->is_fullscreen = fullscreen;
    data->resizeable = !!(swp_flags & WINE_SWP_RESIZABLE);
    data->managed = managed;

    if (!surface)
    {
        if ((client = data->client_surface))
        {
            if (toplevel && NtUserIsWindowVisible(hwnd))
                wayland_client_surface_attach(client, toplevel);
            else
                wayland_client_surface_attach(client, NULL);
        }

        if (data->wayland_surface)
        {
            wayland_win_data_clear_popups(data);
            wayland_surface_destroy(data->wayland_surface);
            data->wayland_surface = NULL;
        }
    }
    else
    {
        if (above) popup_parent = get_popup_parent(data, toplevel_data);
        if (wayland_win_data_create_wayland_surface(data, toplevel_surface, popup_parent))
        {
            wayland_win_data_update_wayland_state(data);
            if (data->wayland_surface->role == WAYLAND_SURFACE_ROLE_SUBSURFACE)
            {
                expose = data->wayland_surface->needs_expose;
                data->wayland_surface->needs_expose = FALSE;
            }
        }
    }

    if (data->wayland_surface && wayland_surface_is_toplevel(data->wayland_surface))
    {
        /* a new toplevel has no parent yet */
        if (!had_toplevel) data->xdg_parent = 0;
        update_parents = wayland_win_data_update_xdg_parent(data, owners, owner_count);
        wl_display_flush(process_wayland.wl_display);
        if (data->wayland_surface->window.state)
            scale = wayland_surface_get_state_scale(data->wayland_surface, data->wayland_surface->window.state, 0);
    }
    else if (had_toplevel)
    {
        /* the windows it owns go to the next owner that is mapped */
        wayland_win_data_clear_xdg_parent(data);
        update_parents = TRUE;
    }

    wayland_win_data_release(data);

    if (scale) wayland_set_toplevel_scale(hwnd, scale, FALSE);
    if (update_parents) NtUserPostMessage(hwnd, WM_WAYLAND_UPDATE_XDG_PARENTS, 0, 0);
    if (expose) NtUserExposeWindowSurface(hwnd, 0, NULL, 0);
}

/***********************************************************************
 *           move_rect_into_virtual_screen
 *
 * The position of a toplevel on the desktop is unknown, but win32 keeps the
 * cursor within the virtual screen, so parts of a window that are outside of it
 * can't be clicked. Returns whether the rect had to be moved.
 */
static BOOL move_rect_into_virtual_screen(RECT *rect)
{
    RECT screen = NtUserGetVirtualScreenRect(MDT_RAW_DPI);
    int dx, dy;

    /* The top left corner takes precedence if the rect doesn't fit. */
    dx = max(min(0, screen.right - rect->right), screen.left - rect->left);
    dy = max(min(0, screen.bottom - rect->bottom), screen.top - rect->top);
    OffsetRect(rect, dx, dy);
    return dx || dy;
}

static void wayland_configure_window(HWND hwnd)
{
    struct wayland_surface *surface;
    INT width, height, window_width, window_height;
    INT window_surf_width, window_surf_height;
    UINT flags = 0;
    uint32_t state;
    DWORD style;
    BOOL needs_enter_size_move = FALSE;
    BOOL needs_exit_size_move = FALSE;
    BOOL restoring_from_minimize = FALSE;
    BOOL map_again, rescale, keep_size;
    struct wayland_surface_config *conf;
    struct wayland_win_data *data;
    double scale;
    RECT rect;

    if (!(data = wayland_win_data_get(hwnd))) return;
    if (!(surface = data->wayland_surface))
    {
        wayland_win_data_release(data);
        return;
    }

    if (!wayland_surface_is_toplevel(surface))
    {
        BOOL needs_contents = wayland_surface_is_popup(surface) && surface->needs_contents;
        BOOL needs_role = surface->role == WAYLAND_SURFACE_ROLE_POPUP && !surface->xdg_popup;

        TRACE("missing xdg_toplevel, returning\n");
        surface->needs_contents = FALSE;
        wayland_win_data_release(data);
        if (needs_contents) ensure_window_surface_contents(hwnd);
        if (needs_role) update_window_role(hwnd);
        return;
    }

    if (surface->requested.serial) conf = &surface->requested;
    else if (surface->processing.serial) conf = &surface->processing;
    else conf = &surface->current;
    state = conf->state;
    width = surface->rescale_width;
    height = surface->rescale_height;
    rescale = width && height;
    map_again = surface->scale_guess_wrong && state == WAYLAND_SURFACE_CONFIG_STATE_TILED &&
                conf->width == width && conf->height == height;

    /* After a wrong guess wait for a config that depends on the size we had. */
    if (conf->width || state || !surface->scale_guess_wrong)
    {
        surface->scale_guess_wrong = FALSE;
        surface->rescale_width = surface->rescale_height = 0;
    }

    /* The compositor wants the size that the window got from a wrong guess of the scale. It isn't
     * the size the application asked for, so show the window as a new one with the right scale. */
    if (map_again)
    {
        TRACE("hwnd=%p mapping again with scale %lf\n", hwnd, surface->window.scale);
        wayland_win_data_clear_popups(data);
        wayland_surface_clear_role(surface);
        wayland_win_data_release(data);
        update_window_role(hwnd);
        return;
    }

    if (!surface->requested.serial)
    {
        /* The compositor doesn't have to send the size that it wants again for a new scale. */
        if (width && height && state && !surface->window.minimized)
        {
            wayland_surface_coords_to_window(surface, width, height, &window_width, &window_height);
            SetRect(&rect, 0, 0, window_width, window_height);
            OffsetRect(&rect, data->rects.visible.left, data->rects.visible.top);
            rect = window_rect_from_visible(&data->rects, rect);
            wayland_win_data_release(data);
            TRACE("hwnd=%p size=%dx%d in the new scale\n", hwnd, width, height);
            NtUserSetRawWindowPos(hwnd, rect, SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER |
                                  SWP_NOMOVE | SWP_NOSENDCHANGING, FALSE);
            return;
        }
        TRACE("requested configure event already handled, returning\n");
        wayland_win_data_release(data);
        return;
    }

    /* Set the scale first, the size depends on it. */
    if ((scale = wayland_surface_get_state_scale(surface, state, NtUserGetWindowLongW(hwnd, GWL_STYLE))))
    {
        wayland_win_data_release(data);
        wayland_set_toplevel_scale(hwnd, scale, FALSE);
        if (!(data = wayland_win_data_get(hwnd))) return;
        if (!(surface = data->wayland_surface) || !wayland_surface_is_toplevel(surface) || !surface->requested.serial)
        {
            wayland_win_data_release(data);
            return;
        }
    }

    surface->processing = surface->requested;
    memset(&surface->requested, 0, sizeof(surface->requested));

    state = surface->processing.state;
    /* Ignore size hints if we don't have a state that requires strict
     * size adherence, in order to avoid spurious resizes. */
    if (state)
    {
        width = surface->processing.width;
        height = surface->processing.height;
    }
    else
    {
        width = height = 0;
    }

    if ((state & WAYLAND_SURFACE_CONFIG_STATE_RESIZING) && !surface->resizing)
    {
        surface->resizing = TRUE;
        needs_enter_size_move = TRUE;
    }

    if (!(state & WAYLAND_SURFACE_CONFIG_STATE_RESIZING) && surface->resizing)
    {
        surface->resizing = FALSE;
        needs_exit_size_move = TRUE;
    }

    /* Transitions between normal/max/fullscreen may entail a frame change. */
    if ((state ^ surface->current.state) &
        (WAYLAND_SURFACE_CONFIG_STATE_MAXIMIZED |
         WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN))
    {
        flags |= SWP_FRAMECHANGED;
    }

    /* The compositor just confirms a size of the window that the application changed since then,
     * which the compositor didn't know yet. It has to follow if the window can't be resized. */
    keep_size = width && height && surface->processing.confirms && !surface->window.resizeable &&
                !rescale && !scale &&
                (surface->window.rect.right - surface->window.rect.left != surface->configured_size.cx ||
                 surface->window.rect.bottom - surface->window.rect.top != surface->configured_size.cy) &&
                !((state | surface->current.state) & (WAYLAND_SURFACE_CONFIG_STATE_MAXIMIZED |
                                                      WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN |
                                                      WAYLAND_SURFACE_CONFIG_STATE_RESIZING));

    wayland_surface_coords_from_window(surface,
                                       surface->window.rect.right -
                                           surface->window.rect.left,
                                       surface->window.rect.bottom -
                                           surface->window.rect.top,
                                       &window_surf_width, &window_surf_height);

    /* If the window is already fullscreen and its size is compatible with what
     * the compositor is requesting, don't force a resize, since some applications
     * are very insistent on a particular fullscreen size (which may not match
     * the monitor size). But do it if the compositor ends the fullscreen state. */
    if ((surface->window.state & WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN) &&
        ((state & WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN) ||
         !(surface->current.state & WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN)) &&
        wayland_surface_config_is_compatible(&surface->processing,
                                             window_surf_width, window_surf_height,
                                             surface->window.state))
    {
        flags |= SWP_NOSIZE;
    }

    /* Don't let rounding change the size if the compositor just confirms it. */
    if (keep_size || (width == window_surf_width && height == window_surf_height))
    {
        window_width = surface->window.rect.right - surface->window.rect.left;
        window_height = surface->window.rect.bottom - surface->window.rect.top;
    }
    else
    {
        wayland_surface_coords_to_window(surface, width, height,
                                         &window_width, &window_height);
    }
    if (width && height && !keep_size)
    {
        surface->configured_size.cx = window_width;
        surface->configured_size.cy = window_height;
    }

    /* Detect a restore from an application-initiated minimize: the last
     * requested config placed the window at the offscreen sentinel position
     * with WS_MINIMIZE, and the compositor is now sending a configure. Ack
     * the configure to avoid a protocol violation and send SC_RESTORE so
     * Win32 runs the full restore sequence (clearing WS_MINIMIZE, restoring
     * position/size, sending WM_SIZE, etc.), which triggers a new configure
     * cycle. */
    restoring_from_minimize = data->rects.window.left <= -32000 &&
                              data->rects.window.top  <= -32000 &&
                              surface->window.minimized;
    if (restoring_from_minimize)
    {
        TRACE("hwnd=%p restoring from minimize\n", hwnd);
        surface->current = surface->processing;
        memset(&surface->processing, 0, sizeof(surface->processing));
        xdg_surface_ack_configure(surface->xdg_surface,
                                  surface->current.serial);
        wayland_win_data_release(data);
        send_message(hwnd, WM_SYSCOMMAND, SC_RESTORE, 0);
        return;
    }

    SetRect(&rect, 0, 0, window_width, window_height);
    OffsetRect(&rect, data->rects.visible.left, data->rects.visible.top);
    if (IsRectEmpty(&rect) || !move_rect_into_virtual_screen(&rect)) flags |= SWP_NOMOVE;
    rect = window_rect_from_visible(&data->rects, rect);

    wayland_win_data_release(data);

    TRACE("processing=%dx%d,%#x\n", width, height, state);

    if (needs_enter_size_move) send_message(hwnd, WM_ENTERSIZEMOVE, 0, 0);
    if (needs_exit_size_move) send_message(hwnd, WM_EXITSIZEMOVE, 0, 0);

    flags |= SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER;
    if (window_width == 0 || window_height == 0) flags |= SWP_NOSIZE;

    style = NtUserGetWindowLongW(hwnd, GWL_STYLE);
    if (!(state & WAYLAND_SURFACE_CONFIG_STATE_MAXIMIZED) != !(style & WS_MAXIMIZE))
        NtUserSetWindowLong(hwnd, GWL_STYLE, style ^ WS_MAXIMIZE, FALSE);

    /* The Wayland maximized and fullscreen states are very strict about
     * surface size, so don't let the application override it. The tiled state
     * is not as strict, but it indicates a strong size preference, so try to
     * respect it. */
    if (state & (WAYLAND_SURFACE_CONFIG_STATE_MAXIMIZED |
                 WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN |
                 WAYLAND_SURFACE_CONFIG_STATE_TILED))
    {
        flags |= SWP_NOSENDCHANGING;
    }

    NtUserSetRawWindowPos(hwnd, rect, flags, FALSE);
}

/**********************************************************************
 *           WAYLAND_WindowMessage
 */
LRESULT WAYLAND_WindowMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
    case WM_WAYLAND_INIT_DISPLAY_DEVICES:
        NtUserCallNoParam(NtUserCallNoParam_DisplayModeChanged);
        return 0;
    case WM_WAYLAND_CONFIGURE:
        wayland_configure_window(hwnd);
        return 0;
    case WM_WAYLAND_SET_FOREGROUND:
        NtUserSetForegroundWindowInternal(hwnd);
        wayland_update_popups(hwnd, FALSE);
        return 0;
    case WM_WAYLAND_UPDATE_XDG_PARENTS:
        wayland_update_xdg_parents();
        wayland_update_popups(hwnd, TRUE);
        return 0;
    case WM_WAYLAND_UPDATE_DECORATIONS:
        NtUserSetWindowPos(hwnd, 0, 0, 0, 0, 0, SWP_NOSIZE | SWP_NOMOVE | SWP_NOZORDER | SWP_NOOWNERZORDER |
                           SWP_NOACTIVATE | SWP_FRAMECHANGED);
        return 0;
    default:
        FIXME("got window msg %x hwnd %p wp %lx lp %lx\n", msg, hwnd, (long)wp, lp);
        return 0;
    }
}

/**********************************************************************
 *           WAYLAND_DesktopWindowProc
 */
LRESULT WAYLAND_DesktopWindowProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    return NtUserMessageCall(hwnd, msg, wp, lp, 0, NtUserDefWindowProc, FALSE);
}

/*****************************************************************
 *		WAYLAND_SetLayeredWindowAttributes
 */
void WAYLAND_SetLayeredWindowAttributes(HWND hwnd, COLORREF key, BYTE alpha, DWORD flags)
{
    struct wayland_win_data *data;

    if (!(data = wayland_win_data_get(hwnd))) return;
    data->layered_attribs_set = TRUE;
    data->update_layered = FALSE;
    wayland_win_data_release(data);
}

static enum xdg_toplevel_resize_edge hittest_to_resize_edge(WPARAM hittest)
{
    switch (hittest)
    {
    case WMSZ_LEFT:        return XDG_TOPLEVEL_RESIZE_EDGE_LEFT;
    case WMSZ_RIGHT:       return XDG_TOPLEVEL_RESIZE_EDGE_RIGHT;
    case WMSZ_TOP:         return XDG_TOPLEVEL_RESIZE_EDGE_TOP;
    case WMSZ_TOPLEFT:     return XDG_TOPLEVEL_RESIZE_EDGE_TOP_LEFT;
    case WMSZ_TOPRIGHT:    return XDG_TOPLEVEL_RESIZE_EDGE_TOP_RIGHT;
    case WMSZ_BOTTOM:      return XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM;
    case WMSZ_BOTTOMLEFT:  return XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM_LEFT;
    case WMSZ_BOTTOMRIGHT: return XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM_RIGHT;
    default:               return XDG_TOPLEVEL_RESIZE_EDGE_NONE;
    }
}

/*****************************************************************
 *		WAYLAND_SetWindowIcons
 */
void WAYLAND_SetWindowIcons(HWND hwnd, HICON icon, const ICONINFO *ii, HICON icon_small, const ICONINFO *ii_small)
{
    struct wayland_surface *surface;
    struct wayland_win_data *data;

    TRACE("hwnd=%p icon=%p ii=%p icon_small=%p ii_small=%p\n", hwnd, icon, ii, icon_small, ii_small);

    if (process_wayland.xdg_toplevel_icon_manager_v1)
    {
        if ((data = wayland_win_data_get(hwnd)))
        {
            if ((surface = data->wayland_surface))
            {
                wayland_surface_set_icon_buffer(surface, ICON_BIG, ii);
                if (icon_small) wayland_surface_set_icon_buffer(surface, ICON_SMALL, ii_small);
                if (wayland_surface_is_toplevel(surface))
                    wayland_surface_assign_icon(surface);
            }
            wayland_win_data_release(data);
        }
    }
}

/***********************************************************************
 *		WAYLAND_SetWindowStyle
 */
void WAYLAND_SetWindowStyle(HWND hwnd, INT offset, STYLESTRUCT *style)
{
    struct wayland_win_data *data;
    DWORD changed = style->styleNew ^ style->styleOld;

    if (hwnd == NtUserGetDesktopWindow()) return;
    if (!(data = wayland_win_data_get(hwnd))) return;

    /* Changing WS_EX_LAYERED resets attributes */
    if (offset == GWL_EXSTYLE && (changed & WS_EX_LAYERED))
    {
        data->layered_attribs_set = FALSE;
        data->update_layered = FALSE;
    }

    wayland_win_data_release(data);
}

/*****************************************************************
 *		WAYLAND_SetWindowText
 */
void WAYLAND_SetWindowText(HWND hwnd, LPCWSTR text)
{
    struct wayland_surface *surface;
    struct wayland_win_data *data;

    TRACE("hwnd=%p text=%s\n", hwnd, wine_dbgstr_w(text));

    if ((data = wayland_win_data_get(hwnd)))
    {
        if ((surface = data->wayland_surface) && wayland_surface_is_toplevel(surface))
            wayland_surface_set_title(surface, text);
        wayland_win_data_release(data);
    }
}

/***********************************************************************
 *          WAYLAND_SysCommand
 */
LRESULT WAYLAND_SysCommand(HWND hwnd, WPARAM wparam, LPARAM lparam, const POINT *pos)
{
    LRESULT ret = -1;
    WPARAM command = wparam & 0xfff0;
    uint32_t button_serial;
    struct wl_seat *wl_seat;
    struct wayland_surface *surface;
    struct wayland_win_data *data;

    TRACE("cmd=%lx hwnd=%p, %lx, %lx\n",
          (long)command, hwnd, (long)wparam, lparam);

    pthread_mutex_lock(&process_wayland.pointer.mutex);
    if (process_wayland.pointer.focused_hwnd == hwnd)
        button_serial = process_wayland.pointer.button_serial;
    else
        button_serial = 0;
    pthread_mutex_unlock(&process_wayland.pointer.mutex);

    if (command == SC_MOVE || command == SC_SIZE)
    {
        if ((data = wayland_win_data_get(hwnd)))
        {
            pthread_mutex_lock(&process_wayland.seat.mutex);
            wl_seat = process_wayland.seat.wl_seat;
            if (wl_seat && (surface = data->wayland_surface) &&
                wayland_surface_is_toplevel(surface) && button_serial)
            {
                if (command == SC_MOVE)
                {
                    xdg_toplevel_move(surface->xdg_toplevel, wl_seat, button_serial);
                }
                else if (command == SC_SIZE)
                {
                    xdg_toplevel_resize(surface->xdg_toplevel, wl_seat, button_serial,
                                        hittest_to_resize_edge(wparam & 0x0f));
                }
            }
            pthread_mutex_unlock(&process_wayland.seat.mutex);
            wayland_win_data_release(data);
            ret = 0;
        }
    }

    wl_display_flush(process_wayland.wl_display);
    return ret;
}

void set_client_surface(HWND hwnd, struct wayland_client_surface *new_client)
{
    HWND toplevel = NtUserGetAncestor(hwnd, GA_ROOT);
    struct wayland_client_surface *old_client;
    struct wayland_win_data *data;

    /* ownership is shared with the callers, the last caller to release
     * its reference will also destroy it and clear our pointer. */

    if (!(data = wayland_win_data_get(hwnd))) return;

    if (new_client != data->client_surface)
    {
        if ((old_client = data->client_surface))
            wayland_client_surface_attach(old_client, NULL);

        if ((data->client_surface = new_client))
        {
            if (toplevel && NtUserIsWindowVisible(hwnd))
                wayland_client_surface_attach(new_client, toplevel);
            else
                wayland_client_surface_attach(new_client, NULL);
        }
    }

    wayland_win_data_release(data);
}

BOOL set_window_surface_contents(HWND hwnd, struct wayland_shm_buffer *shm_buffer, HRGN damage_region)
{
    struct wayland_surface *wayland_surface;
    struct wayland_win_data *data;
    BOOL committed = FALSE, mapped;

    if (!(data = wayland_win_data_get(hwnd))) return FALSE;
    mapped = get_mapped_toplevel(data) != NULL;

    if ((wayland_surface = data->wayland_surface))
    {
        if (wayland_surface_reconfigure(wayland_surface))
        {
            wayland_surface_attach_shm(wayland_surface, shm_buffer, damage_region);
            wayland_surface_commit_contents(wayland_surface);
            committed = TRUE;
        }
        else
        {
            TRACE("Wayland surface not configured yet, not flushing\n");
        }
    }

    /* Update the latest window buffer for the wayland surface. Note that we
     * only care whether the buffer contains the latest window contents,
     * it's irrelevant if it was actually committed or not. */
    if (data->window_contents)
        wayland_shm_buffer_unref(data->window_contents);
    wayland_shm_buffer_ref((data->window_contents = shm_buffer));

    mapped = !mapped && get_mapped_toplevel(data);
    wayland_win_data_release(data);

    /* the toplevel got its first buffer, it can be the parent of the windows it owns now */
    if (mapped) NtUserPostMessage(hwnd, WM_WAYLAND_UPDATE_XDG_PARENTS, 0, 0);

    return committed;
}

struct wayland_shm_buffer *get_window_surface_contents(HWND hwnd)
{
    struct wayland_shm_buffer *shm_buffer;
    struct wayland_win_data *data;

    if (!(data = wayland_win_data_get(hwnd))) return NULL;
    if ((shm_buffer = data->window_contents)) wayland_shm_buffer_ref(shm_buffer);
    wayland_win_data_release(data);

    return shm_buffer;
}

void ensure_window_surface_contents(HWND hwnd)
{
    struct wayland_surface *wayland_surface;
    struct wayland_win_data *data;
    BOOL mapped;

    if (!(data = wayland_win_data_get(hwnd))) return;
    mapped = get_mapped_toplevel(data) != NULL;

    if ((wayland_surface = data->wayland_surface))
    {
        wayland_surface_ensure_contents(wayland_surface);

        /* Handle any processed configure request, to ensure the related
         * surface state is applied by the compositor. */
        if (wayland_surface->processing.serial &&
            wayland_surface->processing.processed &&
            wayland_surface_reconfigure(wayland_surface))
        {
            wayland_surface_commit_contents(wayland_surface);
        }
    }

    mapped = !mapped && get_mapped_toplevel(data);
    wayland_win_data_release(data);

    if (mapped) NtUserPostMessage(hwnd, WM_WAYLAND_UPDATE_XDG_PARENTS, 0, 0);
}
