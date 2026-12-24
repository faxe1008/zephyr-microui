/*
 * Copyright (c) 2025 Fabian Blatz <fabianblatz@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef ZEPHYR_MODULES_MICROUI_ZMU_H_
#define ZEPHYR_MODULES_MICROUI_ZMU_H_

#ifdef __cplusplus
extern "C" {
#endif

#include "microui.h"
#include <zephyr/kernel.h>

/**
 * @typedef mu_process_frame_cb
 * @brief Callback type for per-frame UI processing.
 *
 * This callback is invoked once per display frame by the MicroUI event loop.
 * It should call mu_begin/mu_end and build the UI for the current frame.
 *
 * @param ctx Pointer to the mu_Context that the callback must operate on.
 */
typedef void (*mu_process_frame_cb)(mu_Context *ctx);

/**
 * @brief Get the pointer to the global MicroUI context.
 *
 * Returns a pointer to the single global mu_Context used by the event loop.
 * The returned context is owned by the MicroUI subsystem; callers must not
 * free it. Use this to set fonts, styles, or to inspect state from other code.
 *
 * @return mu_Context* Pointer to the global context (never NULL after init).
 */
mu_Context *mu_get_context(void);

/**
 * @brief Run one frame of the microui update–render loop.
 *
 * Calls the user-provided callback to update the UI state on every tick. If
 * lazy redrawing is enabled, the current state is compared against the
 * previous one: when no changes are detected, rendering is skipped; otherwise,
 * the internal state is updated and the UI is redrawn. When dirty rectangle
 * tracking and clear-before-draw are enabled, a background-color change also
 * triggers rendering even if the command list is unchanged. Dirty regions are
 * updated automatically, and unsupported changes fall back to a full-screen
 * redraw.
 *
 * @return true  if a redraw was performed.
 * @return false if no redraw was necessary.
 */
bool mu_handle_tick(void);

/**
 * @brief Render the current MicroUI context to the display.
 *
 * This function issues the rendering commands to draw the current state of
 * the MicroUI context to the display.
 *
 * @note With CONFIG_MICROUI_DIRTY_RECTS enabled, only regions affected by
 * changed draw commands are cleared, rasterized, and flushed. This tracking is
 * automatic; applications do not need to invalidate or request redraws for
 * normal UI updates. Frames that cannot be isolated fall back to a full-screen
 * redraw. Image pixel bytes and font descriptor/glyph contents are not hashed;
 * in-place changes may not be detected while their hashed pointers and command
 * fields remain unchanged.
 */
void mu_render(void);

/**
 * @brief Check if a redraw is needed.
 *
 * This function checks whether the MicroUI context has changed since the last
 * render.
 *
 * @return true  if a redraw is needed.
 * @return false if no redraw is needed.
 */
bool mu_needs_redraw(void);

/**
 * @brief Initialize the MicroUI library.
 *
 * This must be called once before starting the event loop. It initializes the
 * renderer, the mu context and registers the provided per-frame callback.
 *
 * @param cb Function pointer called for each frame. Must not be NULL.
 *
 * @return int 0 on success, -EINVAL if cb is NULL, or other negative
 *             errno on initialization failure.
 *
 * @note After a successful call, use mu_event_loop_start() to begin the loop.
 * @see mu_event_loop_start, mu_event_loop_stop
 */
int mu_setup(mu_process_frame_cb cb);

#if defined(CONFIG_MICROUI_EVENT_LOOP) || defined(__DOXYGEN__)

/**
 * @brief Start the MicroUI event loop worker.
 *
 * Spawns/starts the work queue / worker thread that runs the periodic
 * render-and-event loop. The event loop will call the frame callback supplied
 * to mu_setup() on each refresh; lazy redraw only skips rendering when the
 * generated command list is unchanged.
 *
 * @return int 0 on success, negative errno on failure.
 *
 * @note The function asserts that a frame callback has been registered;
 *       in production builds where asserts may be disabled you should still
 *       ensure mu_setup() returned success before calling this.
 * @see mu_setup, mu_event_loop_stop
 */
int mu_event_loop_start(void);

/**
 * @brief Stop the MicroUI event loop worker.
 *
 * Stops the worker thread/work-queue and blocks until the queue has stopped.
 * After this returns the frame callback will no longer be invoked.
 *
 * @return int 0 on success, negative errno on failure.
 *
 * @note Calling mu_event_loop_start() after a successful stop is allowed only
 *       if the underlying queue and state are re-initialized as required.
 */
int mu_event_loop_stop(void);

#endif /* CONFIG_MICROUI_EVENT_LOOP */

#if defined(CONFIG_MICROUI_INPUT) || defined(__DOXYGEN__)
/**
 * @brief Poll and handle input events for MicroUI.
 *
 * This function reads raw input (buttons, touch, etc.) from the registered
 * input drivers, translates them into MicroUI events (mouse, keyboard,
 * touch) and feeds them into the mu_Context so the next frame sees them.
 *
 * @note This is intended to be called from the event loop worker; if you
 *       call it from another thread ensure any required synchronization.
 * @see mu_event_loop_start
 *
 * @return true if any input events were handled.
 * @return false if no input events were available.
 */
bool mu_handle_input_events(void);

#endif /* CONFIG_MICROUI_INPUT */

/**
 * @brief Set the background color for MicroUI.
 *
 * This sets the color that will be used to clear the display before drawing
 * MicroUI commands each frame.
 *
 * @param color The color to set as the background (mu_Color).
 *
 * @note The change takes effect on the next frame render.
 *       With dirty rectangle tracking and clear-before-draw enabled, a
 *       background-color change also triggers lazy redraw. Without dirty
 *       tracking, changing the background alone does not change the command
 *       list used by lazy redraw detection.
 */
void mu_set_bg_color(mu_Color color);

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_MODULES_MICROUI_RENDERER_H_ */
