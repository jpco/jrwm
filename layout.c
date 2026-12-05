// layout.c -- Core window layout+rendering logic for JrWM

// This file is responsible for the layout and rendering of windows, making it
// responsible for much of the core "look and feel" of the WM.

// JrWM is free software: you can redistribute it and/or modify it under the
// terms of the GNU General Public License as published by the Free Software
// Foundation, either version 3 of the License, or (at your option) any later
// version.
//
// This program is distributed in the hope that it will be useful, but WITHOUT
// ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
// FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along with
// this program. If not, see <https://www.gnu.org/licenses/>.
//
// Copyright 2026 Isaac Freund, 2026 Jack Conger.  All rights reserved.

#include "jrwm.h"

// Private functions for window management and rendering

static bool valid_rect(struct Rect r) {
	return r.width >= 0 && r.height >= 0;
}

// In-place shrink the boundaries of a Rect to accommodate the given border radius
static void subtract_border(struct Rect *rect, int32_t border) {
	rect->x = rect->x + border;
	rect->y = rect->y + border;
	rect->width  = (rect->width  - border * 2 < 0) ? 0 : rect->width  - border * 2;
	rect->height = (rect->height - border * 2 < 0) ? 0 : rect->height - border * 2;
}

static void render_border(struct Window *window, int thickness, uint32_t *color) {
	river_window_v1_set_borders(window->obj, 15, thickness,
			color[0], color[1], color[2], color[3]);
}

static void unfullscreen_window(struct Window *window) {
	river_window_v1_exit_fullscreen(window->obj);
	river_window_v1_inform_not_fullscreen(window->obj);
	window->fake_fullscreen = false;
	window->fullscreen = false;
}


// Handle creation/deletion of the core objects that all point to each other.
//  - These run before the relevant wl_list in wm is updated
//  - None of these run during a manage or render sequence

// Find a Space for this Output to activate
extern void place_output(struct Output *output) {
	struct Space *space;

	// Set this output as the output for all spaces that don't have one yet.
	// This is required for the river-workspace-v1 implementation.
	wl_list_for_each(space, &wm.spaces, link) {
		if (space->output == NULL) {
			space->output = output;
			if (!space->workspace)
				space->workspace = setup_workspace(space, output);
		}
	}

	// If we have a focused, inactive Space, use that
	struct Seat *seat;
	wl_list_for_each(seat, &wm.seats, link) {
		space = seat->focused;
		if (space->output == NULL || space->output->active != space) {
			output->active = seat->focused;
			seat->focused->output = output;
			return;
		}
	}

	// Otherwise, just pick the first inactive Space
	wl_list_for_each(space, &wm.spaces, link) {
		if (space->output == NULL || space->output->active != space) {
			output->active = space;
			space->output = output;
			return;
		}
	}

	// Fallback: make a new space to use!  This may cause problems
	// with the "nth-space" bindings, but it's better than segfaults.
	space = create_space();
	output->active = space;
	space->output = output;
	wl_list_insert(&wm.spaces, &space->link);
}

// Replace this Output with any other where necessary
extern void replace_output(struct Output *output) {
	struct Output *replacement = NULL, *r;
	struct Space *space;
	struct Seat *seat;

	// Pick a random other Output, if there are any.
	wl_list_for_each(r, &wm.outputs, link)
		if (r != output)
			replacement = r;

	// Assign that Output (or NULL, if no other Outputs exist) to any Spaces
	wl_list_for_each(space, &wm.spaces, link) {
		if (space->output != output)
			continue;
		space->output = replacement;

		if (space->workspace) {
			if (replacement && replacement->group) {
				river_workspace_v1_assign(space->workspace, replacement->group);
			} else {
				river_workspace_v1_destroy(space->workspace);
				space->workspace = NULL;
			}
		}

		// Make the Space active on the new Output if it is focused
		if (space == output->active)
			wl_list_for_each(seat, &wm.seats, link)
				if (space == seat->focused && space->output != NULL)
					space->output->active = space;
	}
}

// Find a Space for this Window to be in
extern void place_window(struct Window *window) {
	// If there is one, pick the first Seat's focused Space
	// TODO: Pick the correct Seat, once we have a way to know what that is
	if (!wl_list_empty(&wm.seats)) {
		struct Seat *seat = wl_container_of(wm.seats.next, seat, link);
		window->space = seat->focused;
	}

	// Fallback: just pick the first Space
	if (window->space == NULL) {
		window->space = wl_container_of(wm.spaces.next, window->space, link);
	}
}

// Place this floating Window on its Output
extern void float_window(struct Window *window) {
	struct Output *output = active_on_output(window->space);
	if (output == NULL)
		return;

	struct Rect bounds = output->windowed;
	window->layout.width = MIN(window->layout.width, bounds.width);
	window->layout.height = MIN(window->layout.height, bounds.height);
	window->layout.x = MAX(bounds.x, (bounds.width - window->layout.width)/2);
	window->layout.y = MAX(bounds.y, (bounds.height - window->layout.height)/2);
}

// Replace this Window with any other where necessary
extern void replace_window(struct Window *window) {
	struct Seat *seat;
	// Unclear if this is even possible, but let's play it safe
	wl_list_for_each(seat, &wm.seats, link)
		if (seat->entered == window)
			seat->entered = NULL;

	if (window->space->focused != window)
		return;
	struct Window *r, *replacement = NULL;

	// Focus the previous window in the space, else the first, else none
	wl_list_for_each_reverse(r, &window->link, link) {
		if (&r->link == &wm.windows)
			break;
		if (r->space == window->space) {
			replacement = r;
			break;
		}
	}
	if (replacement == NULL) {
		wl_list_for_each(r, &window->link, link) {
			if (&r->link == &wm.windows)
				break;
			if (r->space == window->space) {
				replacement = r;
				break;
			}
		}
	}
	window->space->focused = replacement;
}

// Find a Space for this Seat to focus on
extern void place_seat(struct Seat *seat) {
	seat->focused = wl_container_of(wm.spaces.next, seat->focused, link);
}


// Space layout functions

// Monocle layout gives a single tiled window the whole bounds
extern void monocle_layout(struct Space *space, struct Rect bounds) {
	struct Window *window, *top = space->layout_state;
	if (space->focused != NULL && space->focused != top && !space->focused->floating) {
		top = space->focused;
		space->layout_state = space->focused;
	}
	wl_list_for_each(window, &wm.windows, link) {
		if (window->space != space || window->floating || !window->born)
			continue;
		if (window != top) {
			// HACK: Intentionally invalidate Rect to prevent rendering
			window->layout.width = window->layout.height = -1;
			continue;
		}
		if (!window->maximized) {
			river_window_v1_inform_maximized(window->obj);
			window->maximized = true;
		}
		subtract_border(&bounds, monocle_borderpx);
		window->layout = bounds;
	}
}

// Tiled layout performs tiling somewhat similar to that of dwm
extern void tiled_layout(struct Space *space, struct Rect bounds) {
	subtract_border(&bounds, tiled_output_padding);
	int count = 0, w = 0, rightwidth = bounds.width, stackheight = bounds.height;
	struct Window *window;
	wl_list_for_each(window, &wm.windows, link) {
		if (window->space == space && !window->floating && window->born)
			count++;
	}
	int max_main_depth = space->tiled_max_depth;
	int cur_main_depth = MIN(count, max_main_depth);
	wl_list_for_each(window, &wm.windows, link) {
		if (window->space != space || window->floating || !window->born)
			continue;
		if (window->maximized) {
			river_window_v1_inform_unmaximized(window->obj);
			window->maximized = false;
		}
		if (count == 1 || w < max_main_depth) {
			// Left side "main" windows
			window->layout = bounds;
			window->layout.height = stackheight / (cur_main_depth - w);
			if (count > max_main_depth)
				window->layout.width *= space->tiled_splitratio;
		} else {
			// Right side "stacked" windows
			window->layout.x = bounds.x + bounds.width - rightwidth;
			window->layout.width = rightwidth;
			window->layout.height = stackheight / (count - w);
		}

		window->layout.y = bounds.y + bounds.height - stackheight;
		stackheight -= window->layout.height + tiled_margin;

		if (w == max_main_depth - 1) { /* last window on "main" stack? */
			rightwidth -= window->layout.width + tiled_margin;
			stackheight = bounds.height;
		}

		subtract_border(&window->layout, tiled_borderpx);
		w++;
	}
}


// Manage sequence/render sequence functions

// Perform actions for a Window that have been called for by some event, but
// must be done during the manage sequence
extern void manage_window_deferred(struct Window *window) {
	if (window->set_capabilities) {
		river_window_v1_set_capabilities(window->obj,
				RIVER_WINDOW_V1_CAPABILITIES_MAXIMIZE |
				RIVER_WINDOW_V1_CAPABILITIES_FULLSCREEN);
		window->set_capabilities = false;
	}
	if (window->close) {
		river_window_v1_close(window->obj);
		window->close = false;
	}
	if (window->enter_fake_fullscreen) {
		river_window_v1_inform_fullscreen(window->obj);
		window->fake_fullscreen = true;
		window->enter_fake_fullscreen = false;
	}
	if (window->enter_fullscreen) {
		struct Space *space = window->space;
		if (space->output != NULL &&
				space->output->active == space) {
			river_window_v1_inform_fullscreen(window->obj);
			river_window_v1_fullscreen(window->obj,
					space->output->obj);
			window->fullscreen = true;
		}
		window->enter_fullscreen = false;
	}
	if (window->exit_fullscreen) {
		unfullscreen_window(window);
		window->exit_fullscreen = false;
	}
}

// Per-Space focus is technically just internal bookkeeping; this function
// propagates the "real", per-Seat, focus state to the compositor during each
// manage sequence.
// Called at the end of the sequence so that other functions can modify focus
extern void manage_seat_focus(struct Seat *seat) {
	// Change focus, if necessary
	if (seat->moved && seat->entered != NULL) {
		seat->focused = seat->entered->space;
		seat->focused->focused = seat->entered;
	}

	// Propagate focus information to River
	if (seat->focused->output != NULL)
		river_layer_shell_output_v1_set_default(seat->focused->output->ls);
	if (seat->focused->focused != NULL)
		river_seat_v1_focus_window(seat->obj, seat->focused->focused->obj);
	else
		river_seat_v1_clear_focus(seat->obj);

	// Un-fullscreen if there's a layer shell focused
	if (seat->focused->focused != NULL
			&& seat->focused->focused->fullscreen
			&& seat->ls_focused) {
		unfullscreen_window(seat->focused->focused);
	}

	// Warp the pointer to the focused window
	if (pointer_follows_focus && seat->warp && !seat->ls_focused) {
		struct Window *window = seat->focused->focused;
		if (window != NULL) {
			int32_t x = window->layout.x + window->layout.width/2;
			int32_t y = window->layout.y + window->layout.height/2;
			river_seat_v1_pointer_warp(seat->obj, x, y);
		}
	}
	seat->warp = false;
	seat->moved = false;
	seat->entered = NULL;
}

// Perform the main, per-Space, manage sequence logic
extern void manage_space(struct Space *space) {
	struct Output *output = space->output;
	if (output == NULL)
		return;
	if (idle_space(space))
		river_workspace_v1_set_state(space->workspace, RIVER_WORKSPACE_V1_STATE_HIDDEN);
	if (!active_on_output(space))
		return;
	river_workspace_v1_set_state(space->workspace, RIVER_WORKSPACE_V1_STATE_ACTIVE);

	if (space->layout != NULL)
		space->layout(space, output->windowed);

	struct Window *window;
	wl_list_for_each(window, &wm.windows, link) {
		if (window->space != output->active || !valid_rect(window->layout))
			continue;
		if (window->fullscreen && window->space->focused != window)
			unfullscreen_window(window);
		if (window->floating)
			river_window_v1_use_csd(window->obj);
		else
			river_window_v1_use_ssd(window->obj);
		river_window_v1_set_tiled(window->obj,
				(window->floating) ? 0 : 15);
		river_window_v1_propose_dimensions(window->obj,
				window->layout.width,
				window->layout.height);
	}
}

// Perform the main, per-Space, render sequence logic
extern void render_space(struct Space *space) {
	struct Output *output = active_on_output(space);
	if (output == NULL)
		return;

	struct Window *window;
	wl_list_for_each(window, &wm.windows, link) {
		// Hide window on the first frame, see the `born` member comment.
		if (!window->born)
			continue;

		if (window->space != space || !valid_rect(window->layout))
			continue;
		if (window->floating)
			river_node_v1_place_top(window->node);
		else if (space->focused && window != space->focused)
			river_node_v1_place_bottom(window->node);
		river_window_v1_show(window->obj);
		river_node_v1_set_position(window->node,
				window->layout.x, window->layout.y);
		if (window->floating)
			render_border(window, 0, border_color);
		else if (space->layout == monocle_layout)
			render_border(window, monocle_borderpx, border_color);
		else
			render_border(window, tiled_borderpx, border_color);
	}
}

extern void render_seat_focus(struct Seat *seat) {
	struct Window *window = seat->focused->focused;
	if (window == NULL || seat->ls_focused)
		return;
	if (window->floating) {
		render_border(window, 0, focused_color);
		river_node_v1_place_top(window->node);
	}
	else if (seat->focused->layout == monocle_layout)
		render_border(window, monocle_borderpx, focused_color);
	else
		render_border(window, tiled_borderpx, focused_color);
}
