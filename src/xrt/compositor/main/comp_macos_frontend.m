// Copyright 2026, Nick Kennedy
// SPDX-License-Identifier: BSL-1.0
#include "main/comp_macos_frontend.h"
#include "main/comp_compositor.h"
#include "main/comp_macos_headset_display.h"
#include "main/comp_macos_remote_layer.h"
#include "os/os_time.h"
#include "xrt/xrt_device.h"
#include "util/u_desktop_input.h"
#include "util/u_desktop_pose.h"
#include "util/u_macos_display_host.h"
#include "util/u_macos_hosted_client.h"
#include "util/u_misc.h"
#include "util/u_play_area.h"
#include "util/u_room_scan_live.h"
#include "util/u_time.h"
#include "math/m_api.h"

#import <QuartzCore/QuartzCore.h>
#import <Metal/Metal.h>
#include <dispatch/dispatch.h>
#include <math.h>
#include <pthread.h>

struct macos_frontend_ops;
#define MACOS_MAX_HOSTED_LAYERS 8

//! A client's CAContext shown in the headset window (window front-end).
struct macos_hosted_layer
{
	uint32_t client_id;
	CALayerHost *host;
	enum u_macos_display_host_visibility visibility;
	bool session_active;
};

struct comp_macos_frontend
{
	struct comp_compositor *c;
	NSScreen *screen;
	NSWindow *window;
	/* Window front-end: root of the window's layer tree; metal_layer is a sublayer. */
	CALayer *root_layer;
	CAShapeLayer *play_area_layer;
	CAShapeLayer *play_area_estimated_floor_layer;
	/* Window front-end: layers hosted from client processes, above metal_layer. */
	pthread_mutex_t host_mutex;
	struct macos_hosted_layer hosted[MACOS_MAX_HOSTED_LAYERS];
	bool host_registered;
	enum comp_macos_system_view system_view;
	/* Hosted front-end: container around metal_layer, shown by the service. */
	CALayer *hosted_container;
	CAContext *hosted_context;
	/* The headset display, fixed for the session. */
	CGDirectDisplayID display_id;
	/* Simulated HMD in a desktop window (SIMULATED_DESKTOP=1), not full screen. */
	bool desktop;
	/* Layer size in points: the screen, or the desktop window's content. */
	NSSize size;
	char display_name[128];
	/* Owns the layer's container; the presenter only uses metal_layer. */
	const struct macos_frontend_ops *frontend;
	struct u_macos_hosted_client *hosted_client;
	CAMetalLayer *metal_layer;
	uint32_t pixel_width, pixel_height;
};

CGDirectDisplayID
comp_macos_frontend_display_id(NSScreen *screen)
{
	NSNumber *number = [[screen deviceDescription] objectForKey:@"NSScreenNumber"];
	return number != nil ? (CGDirectDisplayID)[number unsignedIntValue] : kCGNullDirectDisplay;
}

static NSScreen *
find_headset_screen(struct comp_compositor *c, enum comp_macos_headset headset, bool log)
{
	NSScreen *best = nil;
	int best_rank = 0;
	for (NSScreen *screen in [NSScreen screens]) {
		CGDirectDisplayID display_id = comp_macos_frontend_display_id(screen);
		if (display_id == kCGNullDirectDisplay) {
			continue;
		}
		const struct comp_macos_display_id display = {
		    .name = [[screen localizedName] UTF8String],
		    .vendor = CGDisplayVendorNumber(display_id),
		    .product = CGDisplayModelNumber(display_id),
		    .width = CGDisplayPixelsWide(display_id),
		};
		if (log) {
			COMP_INFO(c, "macOS display: '%s' (%04x:%04x) %zux%zu", display.name, display.vendor,
			          display.product, display.width, CGDisplayPixelsHigh(display_id));
		}
		int rank = comp_macos_headset_display_rank(headset, &display);
		if (rank > best_rank) {
			best = screen;
			best_rank = rank;
		}
	}
	return best;
}

/*!
 * The PSVR's processor unit swaps its TV pass-through display for the headset's
 * when the driver turns on VR mode, just before the compositor starts. Wait for
 * that through CoreGraphics: NSScreen only learns of new displays from the run
 * loop, so it must not be asked for its list until the display is there.
 */
static void
wait_for_psvr_display(struct comp_compositor *c)
{
	const int64_t deadline = os_monotonic_get_ns() + 5 * (int64_t)U_TIME_1S_IN_NS;
	do {
		CGDirectDisplayID displays[16];
		uint32_t count = 0;
		if (CGGetActiveDisplayList(ARRAY_SIZE(displays), displays, &count) == kCGErrorSuccess) {
			for (uint32_t i = 0; i < count; i++) {
				if (comp_macos_display_is_psvr(CGDisplayVendorNumber(displays[i]),
				                               CGDisplayModelNumber(displays[i]))) {
					return;
				}
			}
		}
		os_nanosleep(50 * U_TIME_1MS_IN_NS);
	} while (os_monotonic_get_ns() < deadline);
	COMP_WARN(c, "The PSVR's display did not appear within 5 s of VR mode; is its HDMI cable connected?");
}

//! The built-in panel, else the main screen.
static NSScreen *
find_desktop_screen(void)
{
	for (NSScreen *screen in [NSScreen screens]) {
		CGDirectDisplayID display_id = comp_macos_frontend_display_id(screen);
		if (display_id != kCGNullDirectDisplay && CGDisplayIsBuiltin(display_id)) {
			return screen;
		}
	}
	return [NSScreen mainScreen];
}

/*!
 * The desktop window's content size in points: the simulated HMD's panel
 * aspect (so nothing is stretched), as large as fits 90% of the visible area.
 * A hosted client computes the same size from the same screen.
 */
static NSSize
desktop_window_size(struct comp_compositor *c, NSScreen *screen)
{
	double aspect = 16.0 / 9.0;
	if (c != NULL && c->xdev != NULL && c->xdev->hmd != NULL && c->xdev->hmd->screens[0].w_pixels > 0 &&
	    c->xdev->hmd->screens[0].h_pixels > 0) {
		aspect = (double)c->xdev->hmd->screens[0].w_pixels / (double)c->xdev->hmd->screens[0].h_pixels;
	}
	NSSize visible = [screen visibleFrame].size;
	double width = fmin(visible.width * 0.9, visible.height * 0.9 * aspect);
	return NSMakeSize(floor(width), floor(width / aspect));
}

/*
 *
 * Front-ends: where the presenter's CAMetalLayer lives.
 *
 * The presenter only needs a CAMetalLayer, the headset's display ID and its
 * pixel size. A front-end provides them and owns whatever the layer sits in.
 * Today that is a borderless window on the headset display.
 *
 */

@interface MonadoHostedPresentNotification : NSObject {
	struct u_macos_hosted_client *_client;
	uint64_t _ticket;
}
- (instancetype)initWithClient:(struct u_macos_hosted_client *)client ticket:(uint64_t)ticket;
- (void)presented;
@end

@implementation MonadoHostedPresentNotification
- (instancetype)initWithClient:(struct u_macos_hosted_client *)client ticket:(uint64_t)ticket
{
	self = [super init];
	if (self) {
		_client = client;
		_ticket = ticket;
		u_macos_hosted_client_reference(client);
	}
	return self;
}
- (void)presented
{
	u_macos_hosted_client_note_presented(_client, _ticket);
}
- (void)dealloc
{
	u_macos_hosted_client_release(_client);
	[super dealloc];
}
@end

/*
 *
 * Desktop window input (SIMULATED_DESKTOP=1).
 *
 * Click captures the pointer; then moving one finger on the trackpad turns the
 * head (yaw and pitch) and two fingers move it across the floor. Esc frees the
 * pointer. The service's main loop pumps AppKit events, so these handlers run
 * on the main thread.
 *
 * With the simulated HMD, the view steers u_desktop_pose and R returns to the
 * starting pose. When a driver takes desktop input (qwerty, QWERTY_ENABLE=1),
 * keys, modifiers, clicks and pointer movement go to it instead.
 *
 */

//! Radians of head rotation per point of pointer movement (0.15 degrees).
#define DESKTOP_RADIANS_PER_POINT 0.0026179939f
//! Metres of head movement per point of two-finger scrolling.
#define DESKTOP_METRES_PER_POINT 0.002f

//! Mac virtual key codes (kVK_*) as USB HID keyboard usages; 0 if not mapped.
static uint16_t
desktop_hid_usage(unsigned short key_code)
{
	switch (key_code) {
	// Letters: HID usage 4 is A, in alphabetical order.
	case 0x00: return 4 + ('a' - 'a');
	case 0x0B: return 4 + ('b' - 'a');
	case 0x08: return 4 + ('c' - 'a');
	case 0x02: return 4 + ('d' - 'a');
	case 0x0E: return 4 + ('e' - 'a');
	case 0x03: return 4 + ('f' - 'a');
	case 0x05: return 4 + ('g' - 'a');
	case 0x04: return 4 + ('h' - 'a');
	case 0x22: return 4 + ('i' - 'a');
	case 0x26: return 4 + ('j' - 'a');
	case 0x28: return 4 + ('k' - 'a');
	case 0x25: return 4 + ('l' - 'a');
	case 0x2E: return 4 + ('m' - 'a');
	case 0x2D: return 4 + ('n' - 'a');
	case 0x1F: return 4 + ('o' - 'a');
	case 0x23: return 4 + ('p' - 'a');
	case 0x0C: return 4 + ('q' - 'a');
	case 0x0F: return 4 + ('r' - 'a');
	case 0x01: return 4 + ('s' - 'a');
	case 0x11: return 4 + ('t' - 'a');
	case 0x20: return 4 + ('u' - 'a');
	case 0x09: return 4 + ('v' - 'a');
	case 0x0D: return 4 + ('w' - 'a');
	case 0x07: return 4 + ('x' - 'a');
	case 0x10: return 4 + ('y' - 'a');
	case 0x06: return 4 + ('z' - 'a');
	case 0x7C: return 79; // Right arrow
	case 0x7B: return 80; // Left arrow
	case 0x7D: return 81; // Down arrow
	case 0x7E:
		return 82; // Up arrow
	// A laptop has no keypad: - and = stand in for keypad - and +.
	case 0x4E:
	case 0x1B: return 86; // Keypad minus
	case 0x45:
	case 0x18: return 87;  // Keypad plus
	case 0x3B: return 224; // Left control
	case 0x38: return 225; // Left shift
	case 0x3A: return 226; // Left option (alt)
	default: return 0;
	}
}

//! Device-dependent modifier bits (NX_DEVICEL*KEYMASK): one side of each pair.
static NSEventModifierFlags
desktop_left_modifier_mask(unsigned short key_code)
{
	switch (key_code) {
	case 0x3B: return 0x01; // Left control
	case 0x38: return 0x02; // Left shift
	case 0x3A: return 0x20; // Left option
	default: return 0;
	}
}

static void
desktop_push_button(enum u_desktop_input_type type, enum u_desktop_input_button button)
{
	struct u_desktop_input_event input = {.type = type, .button = button};
	u_desktop_input_push(&input);
}

@interface MonadoDesktopView : NSView <NSWindowDelegate> {
	BOOL _captured;
}
- (void)releasePointer;
@end

@implementation MonadoDesktopView
- (BOOL)acceptsFirstResponder
{
	return YES;
}
- (BOOL)acceptsFirstMouse:(NSEvent *)event
{
	return YES;
}
- (void)viewDidMoveToWindow
{
	[[NSNotificationCenter defaultCenter] removeObserver:self];
	if ([self window] != nil) {
		// Never keep the pointer captured behind another window.
		[[NSNotificationCenter defaultCenter] addObserver:self
		                                         selector:@selector(windowDidResignKey:)
		                                             name:NSWindowDidResignKeyNotification
		                                           object:[self window]];
	}
}
- (void)windowDidResignKey:(NSNotification *)notification
{
	[self releasePointer];
	// Key-up events for keys still held go to the next window.
	struct u_desktop_input_event input = {.type = U_DESKTOP_INPUT_FOCUS_LOST};
	u_desktop_input_push(&input);
}
- (BOOL)windowShouldClose:(NSWindow *)sender
{
	// The service owns the window: ask it to stop, and close with it.
	[self releasePointer];
	u_macos_display_host_request_close();
	return NO;
}
- (void)capturePointer
{
	if (_captured) {
		return;
	}
	_captured = YES;
	CGAssociateMouseAndMouseCursorPosition(false);
	[NSCursor hide];
}
- (void)releasePointer
{
	if (!_captured) {
		return;
	}
	_captured = NO;
	CGAssociateMouseAndMouseCursorPosition(true);
	[NSCursor unhide];
}
//! The first click captures the pointer; later ones are controller buttons.
- (void)button:(enum u_desktop_input_button)button down:(BOOL)down
{
	if (!_captured) {
		if (down) {
			[self capturePointer];
		}
		return;
	}
	desktop_push_button(down ? U_DESKTOP_INPUT_BUTTON_DOWN : U_DESKTOP_INPUT_BUTTON_UP, button);
}
- (void)mouseDown:(NSEvent *)event
{
	[self button:U_DESKTOP_INPUT_BUTTON_LEFT down:YES];
}
- (void)mouseUp:(NSEvent *)event
{
	[self button:U_DESKTOP_INPUT_BUTTON_LEFT down:NO];
}
- (void)rightMouseDown:(NSEvent *)event
{
	[self button:U_DESKTOP_INPUT_BUTTON_RIGHT down:YES];
}
- (void)rightMouseUp:(NSEvent *)event
{
	[self button:U_DESKTOP_INPUT_BUTTON_RIGHT down:NO];
}
- (void)otherMouseDown:(NSEvent *)event
{
	[self button:U_DESKTOP_INPUT_BUTTON_MIDDLE down:YES];
}
- (void)otherMouseUp:(NSEvent *)event
{
	[self button:U_DESKTOP_INPUT_BUTTON_MIDDLE down:NO];
}
- (void)look:(NSEvent *)event
{
	if (!_captured) {
		return;
	}
	struct u_desktop_input_event input = {
	    .type = U_DESKTOP_INPUT_LOOK,
	    .x = (float)[event deltaX],
	    .y = (float)[event deltaY],
	};
	if (u_desktop_input_push(&input)) {
		return;
	}
	// Pointer right turns right (negative yaw); pointer up (negative deltaY) looks up.
	u_desktop_pose_rotate(-input.x * DESKTOP_RADIANS_PER_POINT, -input.y * DESKTOP_RADIANS_PER_POINT);
}
- (void)mouseMoved:(NSEvent *)event
{
	[self look:event];
}
- (void)mouseDragged:(NSEvent *)event
{
	[self look:event];
}
- (void)rightMouseDragged:(NSEvent *)event
{
	[self look:event];
}
- (void)otherMouseDragged:(NSEvent *)event
{
	[self look:event];
}
- (void)scrollWheel:(NSEvent *)event
{
	// Ignore inertial scrolling: movement stops when the fingers lift.
	if ([event momentumPhase] != NSEventPhaseNone) {
		return;
	}
	CGFloat dx = [event scrollingDeltaX];
	CGFloat dy = [event scrollingDeltaY];
	if (![event hasPreciseScrollingDeltas]) {
		// A mouse wheel changes qwerty's movement speed, as in its SDL window.
		struct u_desktop_input_event wheel = {.type = U_DESKTOP_INPUT_WHEEL, .y = (float)dy};
		if (u_desktop_input_push(&wheel)) {
			return;
		}
		// Otherwise it moves, in lines rather than points.
		dx *= 10.0;
		dy *= 10.0;
	}
	// Recover the fingers' direction whatever the natural-scrolling setting.
	CGFloat fingers_right = [event isDirectionInvertedFromDevice] ? dx : -dx;
	CGFloat fingers_up = [event isDirectionInvertedFromDevice] ? -dy : dy;
	// Fingers away from you move forward, as on a joystick.
	struct u_desktop_input_event input = {
	    .type = U_DESKTOP_INPUT_MOVE,
	    .x = (float)fingers_right * DESKTOP_METRES_PER_POINT,
	    .y = (float)fingers_up * DESKTOP_METRES_PER_POINT,
	};
	if (!u_desktop_input_push(&input)) {
		u_desktop_pose_move(input.x, input.y);
	}
}
- (void)key:(NSEvent *)event down:(BOOL)down
{
	struct u_desktop_input_event input = {
	    .type = down ? U_DESKTOP_INPUT_KEY_DOWN : U_DESKTOP_INPUT_KEY_UP,
	    .key = desktop_hid_usage([event keyCode]),
	    // Only key events answer isARepeat; modifier (flags-changed) events throw.
	    .repeat = [event type] == NSEventTypeKeyDown && [event isARepeat],
	};
	if (input.key != 0) {
		u_desktop_input_push(&input);
	}
}
- (void)keyDown:(NSEvent *)event
{
	if ([event keyCode] == 53) { // Escape
		[self releasePointer];
		return;
	}
	if (u_desktop_input_active()) {
		[self key:event down:YES];
		return;
	}
	NSString *chars = [event charactersIgnoringModifiers];
	if ([chars caseInsensitiveCompare:@"r"] == NSOrderedSame) {
		u_desktop_pose_reset();
	}
}
- (void)keyUp:(NSEvent *)event
{
	[self key:event down:NO];
}
- (void)flagsChanged:(NSEvent *)event
{
	// Modifier keys arrive here, not as key events: down while their bit is set.
	NSEventModifierFlags mask = desktop_left_modifier_mask([event keyCode]);
	if (mask != 0) {
		[self key:event down:([event modifierFlags] & mask) != 0];
	}
}
- (void)dealloc
{
	[[NSNotificationCenter defaultCenter] removeObserver:self];
	[self releasePointer];
	[super dealloc];
}
@end

struct macos_frontend_ops
{
	const char *name;
	/*!
	 * Set cwm->metal_layer (retained, contentsScale set), cwm->display_id,
	 * cwm->pixel_width/height and cwm->display_name. Nothing is on screen yet.
	 */
	bool (*create)(struct comp_macos_frontend *cwm);
	//! Put the layer on screen, once the presenter has configured it.
	void (*show)(struct comp_macos_frontend *cwm);
	void (*set_title)(struct comp_macos_frontend *cwm, const char *title);
	bool (*is_visible)(struct comp_macos_frontend *cwm);
	//! Release what create made, except cwm->metal_layer. Safe after a failed create.
	void (*destroy)(struct comp_macos_frontend *cwm);
};

static NSScreen *
macos_frontend_select_display(struct comp_macos_frontend *cwm)
{
	struct comp_compositor *c = cwm->c;
	if (u_desktop_pose_enabled()) {
		NSScreen *screen = find_desktop_screen();
		CGDirectDisplayID display_id =
		    screen != nil ? comp_macos_frontend_display_id(screen) : kCGNullDirectDisplay;
		if (display_id == kCGNullDirectDisplay) {
			COMP_ERROR(c, "SIMULATED_DESKTOP: no usable desktop display");
			return nil;
		}
		NSSize size = desktop_window_size(c, screen);
		double scale = [screen backingScaleFactor];
		cwm->desktop = true;
		cwm->size = size;
		cwm->display_id = display_id;
		cwm->pixel_width = (uint32_t)lround(size.width * scale);
		cwm->pixel_height = (uint32_t)lround(size.height * scale);
		snprintf(cwm->display_name, sizeof(cwm->display_name), "%s (simulated HMD window)",
		         [[screen localizedName] UTF8String]);
		COMP_INFO(c, "SIMULATED_DESKTOP: %ux%u pixel window on '%s'", cwm->pixel_width, cwm->pixel_height,
		          [[screen localizedName] UTF8String]);
		return screen;
	}
	enum comp_macos_headset headset = comp_macos_headset_from_xdev(c->xdev);
	NSScreen *screen = find_headset_screen(c, headset, true);
	if (screen == nil) {
		// Launchers search the log for "Could not find a display named 'PS VR2'".
		COMP_ERROR(c, "Could not find a display %s",
		           headset == COMP_MACOS_HEADSET_PSVR    ? "for the PSVR"
		           : headset == COMP_MACOS_HEADSET_PSVR2 ? "named 'PS VR2' or a 4000-pixel-wide fallback"
		                                                 : "named 'PS VR2', a 4000-pixel-wide fallback or a PSVR");
		return nil;
	}
	CGDirectDisplayID display_id = comp_macos_frontend_display_id(screen);
	size_t width = display_id != kCGNullDirectDisplay ? CGDisplayPixelsWide(display_id) : 0;
	size_t height = display_id != kCGNullDirectDisplay ? CGDisplayPixelsHigh(display_id) : 0;
	if (width == 0 || height == 0) {
		COMP_ERROR(c, "Selected macOS display has no usable display ID or pixel size");
		return nil;
	}
	cwm->display_id = display_id;
	cwm->size = [screen frame].size;
	cwm->pixel_width = (uint32_t)width;
	cwm->pixel_height = (uint32_t)height;
	snprintf(cwm->display_name, sizeof(cwm->display_name), "%s", [[screen localizedName] UTF8String]);
	return screen;
}

static CAMetalLayer *
macos_frontend_create_metal_layer(struct comp_macos_frontend *cwm, NSScreen *screen)
{
	id<MTLDevice> device = MTLCreateSystemDefaultDevice();
	if (device == nil) {
		COMP_ERROR(cwm->c, "Failed to create the default Metal device");
		return nil;
	}
	NSSize size = cwm->size;
	CAMetalLayer *layer = [[CAMetalLayer alloc] init];
	[layer setDevice:device];
	[device release];
	[layer setPixelFormat:MTLPixelFormatBGRA8Unorm];
	[layer setFramebufferOnly:NO];
	[layer setContentsScale:[screen backingScaleFactor]];
	[layer setAnchorPoint:CGPointZero];
	[layer setFrame:CGRectMake(0, 0, size.width, size.height)];
	[layer setAutoresizingMask:kCALayerWidthSizable | kCALayerHeightSizable];
	return layer;
}

static bool
macos_window_frontend_create(struct comp_macos_frontend *cwm)
{
	struct comp_compositor *c = cwm->c;

	/*
	 * AppKit raises an uncaught exception, aborting the service, if a window
	 * is made off the main thread. The service creates the system on the main
	 * thread at startup; if that fails, a client's request retries it on that
	 * client's IPC thread, which holds the server's global lock, so handing the
	 * work to the main loop could deadlock. Fail that retry instead: with
	 * IPC_EXIT_WHEN_IDLE the next client gets a fresh service.
	 */
	if (![NSThread isMainThread]) {
		COMP_ERROR(c,
		           "The headset window can only be created on the main thread; the startup attempt failed, so "
		           "restart the service to retry");
		return false;
	}

	NSScreen *screen = macos_frontend_select_display(cwm);
	if (screen == nil) {
		return false;
	}
	[NSApplication sharedApplication];
	[NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
	[NSApp finishLaunching];

	NSRect content_rect = [screen frame];
	NSWindowStyleMask style = NSWindowStyleMaskBorderless;
	if (cwm->desktop) {
		// An ordinary, fixed-size window: the target size follows it.
		NSRect visible = [screen visibleFrame];
		content_rect = NSMakeRect(NSMidX(visible) - cwm->size.width / 2, NSMidY(visible) - cwm->size.height / 2,
		                          cwm->size.width, cwm->size.height);
		style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable;
	}
	NSWindow *window = [[NSWindow alloc] initWithContentRect:content_rect
	                                               styleMask:style
	                                                 backing:NSBackingStoreBuffered
	                                                   defer:NO
	                                                  screen:screen];
	if (window == nil) {
		COMP_ERROR(c, "Failed to create the macOS PS VR2 window");
		return false;
	}
	// Teardown closes then releases; a default close would release it too.
	[window setReleasedWhenClosed:NO];

	CAMetalLayer *metal_layer = macos_frontend_create_metal_layer(cwm, screen);
	if (metal_layer == nil) {
		[window release];
		return false;
	}

	/*
	 * The window hosts its own layer tree: a root layer holding the
	 * presenter's CAMetalLayer. Layers hosted from client processes can then
	 * sit beside it, and the presenter's layer can be hidden on its own while
	 * a client is shown. This replaces an MTKView, whose layer AppKit owns.
	 */
	NSSize size = cwm->size;
	NSRect content_frame = NSMakeRect(0, 0, size.width, size.height);
	NSView *content_view = cwm->desktop ? [[MonadoDesktopView alloc] initWithFrame:content_frame]
	                                    : [[NSView alloc] initWithFrame:content_frame];
	CALayer *root_layer = [[CALayer alloc] init];
	CGColorRef black = CGColorCreateGenericRGB(0.0, 0.0, 0.0, 1.0);
	[root_layer setBackgroundColor:black];
	CGColorRelease(black);
	[root_layer setFrame:CGRectMake(0, 0, size.width, size.height)];
	[content_view setLayer:root_layer];
	[content_view setWantsLayer:YES];
	[window setContentView:content_view];
	if (cwm->desktop) {
		// The close button stops the service (windowShouldClose:).
		[window setDelegate:(MonadoDesktopView *)content_view];
	}
	[content_view release];

	[root_layer addSublayer:metal_layer];

	cwm->screen = [screen retain];
	cwm->window = window;
	cwm->root_layer = root_layer;
	cwm->metal_layer = metal_layer;
	return true;
}


/*
 *
 * Window front-end: hosting client layers.
 *
 * A client that composites in its own process presents into a CAContext and
 * the service shows it here through a CALayerHost, above the presenter's own
 * layer. Registered with u_macos_display_host so the IPC server can reach it.
 *
 */

//! Apply the host's override without changing any client's requested visibility.
static void
macos_host_update_service_layer_locked(struct comp_macos_frontend *cwm)
{
	bool exclusive = false;
	for (uint32_t i = 0; i < MACOS_MAX_HOSTED_LAYERS; i++) {
		struct macos_hosted_layer *entry = &cwm->hosted[i];
		exclusive |= entry->host != nil && entry->visibility == U_MACOS_DISPLAY_HOST_EXCLUSIVE;
		entry->host.hidden = cwm->system_view == COMP_MACOS_SYSTEM_VIEW_VISIBLE ||
		                     entry->visibility == U_MACOS_DISPLAY_HOST_HIDDEN;
	}
	[cwm->metal_layer setHidden:exclusive && cwm->system_view == COMP_MACOS_SYSTEM_VIEW_OFF];
}

bool
comp_macos_frontend_has_active_host(struct comp_macos_frontend *cwm)
{
	bool active = false;
	pthread_mutex_lock(&cwm->host_mutex);
	for (uint32_t i = 0; i < MACOS_MAX_HOSTED_LAYERS; i++) {
		active |= cwm->hosted[i].session_active;
	}
	pthread_mutex_unlock(&cwm->host_mutex);
	return active;
}

void
comp_macos_frontend_set_system_view(struct comp_macos_frontend *cwm, enum comp_macos_system_view view)
{
	@autoreleasepool {
		pthread_mutex_lock(&cwm->host_mutex);
		if (cwm->system_view != view) {
			cwm->system_view = view;
			[CATransaction begin];
			[CATransaction setDisableActions:YES];
			macos_host_update_service_layer_locked(cwm);
			[CATransaction commit];
			[CATransaction flush];
			COMP_INFO(cwm->c, "System passthrough visibility %d", (int)view);
		}
		pthread_mutex_unlock(&cwm->host_mutex);
	}
}

// The PS VR2 mesh maps panel UV to undistorted UV. Invert its green channel so
// the world-space grid is prewarped to the headset's display like an XR layer.
static bool
play_area_project(struct xrt_device *head,
                  uint32_t eye,
                  const struct xrt_pose *eye_from_world,
                  const struct xrt_fov *fov,
                  struct xrt_vec3 world,
                  CGSize size,
                  CGPoint *out)
{
	if (head == NULL || head->compute_distortion == NULL) {
		return false;
	}
	struct xrt_vec3 p;
	math_pose_transform_point(eye_from_world, &world, &p);
	if (p.z >= -0.05f) {
		return false;
	}
	const float left = tanf(fov->angle_left), right = tanf(fov->angle_right);
	const float up = tanf(fov->angle_up), down = tanf(fov->angle_down);
	const float u = (p.x / -p.z - left) / (right - left);
	const float v = (up - p.y / -p.z) / (up - down);
	if (!(u >= 0 && u <= 1 && v >= 0 && v <= 1)) {
		return false;
	}

	float x = u, y = v;
	const float step = 0.002f;
	for (unsigned i = 0; i < 7; i++) {
		struct xrt_uv_triplet uv, dx, dy;
		if (head->compute_distortion(head, eye, x, y, &uv) != XRT_SUCCESS) {
			return false;
		}
		const float ex = u - uv.g.x, ey = v - uv.g.y;
		if (fabsf(ex) + fabsf(ey) < 0.001f) {
			*out = CGPointMake((eye + x) * size.width * 0.5, y * size.height);
			return true;
		}
		if (head->compute_distortion(head, eye, x + step, y, &dx) != XRT_SUCCESS ||
		    head->compute_distortion(head, eye, x, y + step, &dy) != XRT_SUCCESS) {
			return false;
		}
		const float a = dx.g.x - uv.g.x, b = dy.g.x - uv.g.x;
		const float c = dx.g.y - uv.g.y, d = dy.g.y - uv.g.y;
		const float determinant = a * d - b * c;
		if (fabsf(determinant) < 1e-8f) {
			return false;
		}
		x += step * (d * ex - b * ey) / determinant;
		y += step * (a * ey - c * ex) / determinant;
		if (!(x >= 0 && x <= 1 && y >= 0 && y <= 1)) {
			return false;
		}
	}
	return false;
}

static void
play_area_line(CGMutablePathRef path,
               struct xrt_device *head,
               uint32_t eye,
               const struct xrt_pose *eye_from_world,
               const struct xrt_fov *fov,
               CGSize size,
               struct xrt_vec3 a,
               struct xrt_vec3 b)
{
	bool pen_down = false;
	for (unsigned i = 0; i <= 24; i++) {
		const float t = (float)i / 24;
		const struct xrt_vec3 point = {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t};
		CGPoint screen_point;
		const bool visible = play_area_project(head, eye, eye_from_world, fov, point, size, &screen_point);
		if (visible && pen_down) {
			CGPathAddLineToPoint(path, NULL, screen_point.x, screen_point.y);
		} else if (visible) {
			CGPathMoveToPoint(path, NULL, screen_point.x, screen_point.y);
		}
		pen_down = visible;
	}
}

static void
play_area_triangle(CGMutablePathRef path,
                   struct xrt_device *head,
                   uint32_t eye,
                   const struct xrt_pose *eye_from_world,
                   const struct xrt_fov *fov,
                   CGSize size,
                   const struct u_room_scan_triangle *tri)
{
	CGPoint p[3];
	for (uint32_t k = 0; k < 3; k++) {
		if (!play_area_project(head, eye, eye_from_world, fov, tri->v[k], size, &p[k])) {
			return;
		}
	}
	CGPathMoveToPoint(path, NULL, p[0].x, p[0].y);
	CGPathAddLineToPoint(path, NULL, p[1].x, p[1].y);
	CGPathAddLineToPoint(path, NULL, p[2].x, p[2].y);
	CGPathCloseSubpath(path);
}

void
comp_macos_frontend_draw_play_area(struct comp_macos_frontend *cwm,
                                   const struct u_play_area_view *view,
                                   const struct xrt_pose *eye_poses,
                                   const struct xrt_fov *fovs)
{
	@autoreleasepool {
		pthread_mutex_lock(&cwm->host_mutex);
		if (cwm->play_area_layer == nil && view == NULL) {
			pthread_mutex_unlock(&cwm->host_mutex);
			return;
		}
		[CATransaction begin];
		[CATransaction setDisableActions:YES];
		if (view == NULL) {
			cwm->play_area_layer.hidden = YES;
			cwm->play_area_estimated_floor_layer.hidden = YES;
		} else {
			if (cwm->play_area_layer == nil) {
				cwm->play_area_layer = [CAShapeLayer layer];
				cwm->play_area_layer.zPosition = 100;
				cwm->play_area_layer.fillColor = nil;
				cwm->play_area_layer.lineWidth = 2.0;
				[cwm->root_layer addSublayer:cwm->play_area_layer];
				COMP_INFO(cwm->c, "Play area overlay created in headset display host");
			}
			const bool show_estimate = view->editing && !view->floor_ready;
			if (show_estimate && cwm->play_area_estimated_floor_layer == nil) {
				CAShapeLayer *layer = [CAShapeLayer layer];
				layer.zPosition = 101;
				layer.fillColor = nil;
				layer.lineWidth = 2.5;
				layer.lineDashPattern = @[@10, @8];
				layer.strokeColor = [NSColor colorWithRed:1 green:0.72 blue:0.27 alpha:0.95].CGColor;
				layer.geometryFlipped = YES;
				[cwm->root_layer addSublayer:layer];
				cwm->play_area_estimated_floor_layer = layer;
			}
			const CGSize size = cwm->root_layer.bounds.size;
			cwm->play_area_estimated_floor_layer.frame = cwm->root_layer.bounds;
			cwm->play_area_layer.frame = cwm->root_layer.bounds;
			cwm->play_area_layer.geometryFlipped = YES;
			struct xrt_device *head = cwm->c->xdev;
			const struct u_play_area_polygon *polygon = &view->polygon;
			struct u_room_scan_live_mesh live_mesh;
			const bool has_live_mesh = view->editing && u_room_scan_live_snapshot_active(&live_mesh);
			CGMutablePathRef path = CGPathCreateMutable();
			CGMutablePathRef estimated_floor = show_estimate ? CGPathCreateMutable() : NULL;
			CGMutablePathRef floor_grid = show_estimate ? estimated_floor : path;
			for (uint32_t eye = 0; eye < 2; eye++) {
				struct xrt_pose eye_from_world;
				math_pose_invert(&eye_poses[eye], &eye_from_world);
				const struct xrt_fov *fov = &fovs[eye];
				const float y = polygon->floor_y;
				if (has_live_mesh) {
					for (uint32_t t = 0; t < live_mesh.triangle_count; t++) {
						play_area_triangle(path, head, eye, &eye_from_world, fov, size,
						                   &live_mesh.triangles[t]);
					}
				}
				if (view->editing) {
					const float x = floorf(eye_poses[eye].position.x * 2) * 0.5f;
					const float z = floorf(eye_poses[eye].position.z * 2) * 0.5f;
					for (int i = -3; i <= 3; i++) {
						const float offset = i * 0.5f;
						play_area_line(floor_grid, head, eye, &eye_from_world, fov, size,
						               (struct xrt_vec3){x + offset, y, z - 1.5f},
						               (struct xrt_vec3){x + offset, y, z + 1.5f});
						play_area_line(floor_grid, head, eye, &eye_from_world, fov, size,
						               (struct xrt_vec3){x - 1.5f, y, z + offset},
						               (struct xrt_vec3){x + 1.5f, y, z + offset});
					}
				}
				if (view->has_pointer) {
					const struct xrt_vec3 a = view->pointer;
					play_area_line(path, head, eye, &eye_from_world, fov, size,
					               (struct xrt_vec3){a.x - 0.09f, y, a.z},
					               (struct xrt_vec3){a.x + 0.09f, y, a.z});
					play_area_line(path, head, eye, &eye_from_world, fov, size,
					               (struct xrt_vec3){a.x, y, a.z - 0.09f},
					               (struct xrt_vec3){a.x, y, a.z + 0.09f});
				}
				for (uint32_t i = 0; i < polygon->count; i++) {
					const struct xrt_vec2 a = polygon->points[i];
					if (view->editing) {
						play_area_line(path, head, eye, &eye_from_world, fov, size,
						               (struct xrt_vec3){a.x - 0.06f, y, a.y},
						               (struct xrt_vec3){a.x + 0.06f, y, a.y});
						play_area_line(path, head, eye, &eye_from_world, fov, size,
						               (struct xrt_vec3){a.x, y, a.y - 0.06f},
						               (struct xrt_vec3){a.x, y, a.y + 0.06f});
					}
					if (i + 1 == polygon->count && polygon->count < 3) {
						break;
					}
					const struct xrt_vec2 b = polygon->points[(i + 1) % polygon->count];
					play_area_line(path, head, eye, &eye_from_world, fov, size,
					               (struct xrt_vec3){a.x, y, a.y}, (struct xrt_vec3){b.x, y, b.y});
					if (!view->editing) {
						play_area_line(path, head, eye, &eye_from_world, fov, size,
						               (struct xrt_vec3){a.x, y + 1, a.y},
						               (struct xrt_vec3){b.x, y + 1, b.y});
						play_area_line(path, head, eye, &eye_from_world, fov, size,
						               (struct xrt_vec3){a.x, y, a.y},
						               (struct xrt_vec3){a.x, y + 1, a.y});
					}
				}
			}
			if (!view->editing && CGPathIsEmpty(path)) {
				// Keep a visible warning when the boundary is wholly outside the field of view.
				for (unsigned eye = 0; eye < 2; eye++) {
					const CGFloat center = (0.25 + eye * 0.5) * size.width;
					CGPathAddRect(path, NULL, CGRectMake(center - 12, size.height * 0.39, 24, 10));
				}
			}
			cwm->play_area_estimated_floor_layer.path = estimated_floor;
			cwm->play_area_estimated_floor_layer.hidden = !show_estimate;
			if (estimated_floor != NULL) {
				CGPathRelease(estimated_floor);
			}
			cwm->play_area_layer.path = path;
			CGPathRelease(path);
			cwm->play_area_layer.strokeColor =
			    (view->editing ? [NSColor colorWithRed:0.35 green:0.85 blue:1 alpha:0.9]
			                   : [NSColor colorWithRed:1 green:0.45 blue:0.12 alpha:0.95])
			        .CGColor;
			cwm->play_area_layer.hidden = NO;
		}
		[CATransaction commit];
		[CATransaction flush];
		pthread_mutex_unlock(&cwm->host_mutex);
	}
}

static struct macos_hosted_layer *
macos_host_find_locked(struct comp_macos_frontend *cwm, uint32_t client_id, bool allocate)
{
	struct macos_hosted_layer *free_entry = NULL;
	for (uint32_t i = 0; i < MACOS_MAX_HOSTED_LAYERS; i++) {
		struct macos_hosted_layer *entry = &cwm->hosted[i];
		if (entry->host != nil && entry->client_id == client_id) {
			return entry;
		}
		if (entry->host == nil && free_entry == NULL) {
			free_entry = entry;
		}
	}
	return allocate ? free_entry : NULL;
}

static void
macos_host_remove_locked(struct macos_hosted_layer *entry)
{
	[entry->host removeFromSuperlayer];
	[entry->host release];
	entry->host = nil;
	entry->client_id = 0;
	entry->visibility = U_MACOS_DISPLAY_HOST_HIDDEN;
	entry->session_active = false;
}

static xrt_result_t
macos_host_attach(void *ctx, uint32_t client_id, uint32_t context_id)
{
	struct comp_macos_frontend *cwm = (struct comp_macos_frontend *)ctx;
	if (!comp_macos_remote_layer_supported()) {
		COMP_WARN(cwm->c, "Client %u asked to be hosted, but the remote layer API is unavailable", client_id);
		return XRT_ERROR_FEATURE_NOT_SUPPORTED;
	}

	xrt_result_t xret = XRT_SUCCESS;
	@autoreleasepool {
		pthread_mutex_lock(&cwm->host_mutex);
		struct macos_hosted_layer *entry = macos_host_find_locked(cwm, client_id, true);
		CALayerHost *host = entry != NULL ? comp_macos_remote_layer_create_host(context_id) : nil;
		if (entry == NULL || host == nil) {
			xret = XRT_ERROR_ALLOCATION;
		} else {
			[CATransaction begin];
			[CATransaction setDisableActions:YES];
			if (entry->host != nil) {
				macos_host_remove_locked(entry);
			}
			host.hidden = YES;
			// Added after the presenter's layer, so it is drawn above it.
			[cwm->root_layer addSublayer:host];
			entry->client_id = client_id;
			entry->host = host;
			entry->visibility = U_MACOS_DISPLAY_HOST_HIDDEN;
			macos_host_update_service_layer_locked(cwm);
			[CATransaction commit];
			[CATransaction flush];
		}
		pthread_mutex_unlock(&cwm->host_mutex);
	}

	if (xret == XRT_SUCCESS) {
		COMP_INFO(cwm->c, "Hosting client %u (CAContext %u) in the headset window", client_id, context_id);
	} else {
		COMP_ERROR(cwm->c, "Could not host client %u (CAContext %u)", client_id, context_id);
	}
	return xret;
}

static xrt_result_t
macos_host_set_visibility(void *ctx, uint32_t client_id, enum u_macos_display_host_visibility visibility)
{
	struct comp_macos_frontend *cwm = (struct comp_macos_frontend *)ctx;
	xrt_result_t xret = XRT_SUCCESS;
	@autoreleasepool {
		pthread_mutex_lock(&cwm->host_mutex);
		struct macos_hosted_layer *entry = macos_host_find_locked(cwm, client_id, false);
		if (entry == NULL) {
			xret = XRT_ERROR_INVALID_ARGUMENT;
		} else {
			[CATransaction begin];
			[CATransaction setDisableActions:YES];
			if (entry->visibility == U_MACOS_DISPLAY_HOST_HIDDEN &&
			    visibility != U_MACOS_DISPLAY_HOST_HIDDEN) {
				// The client being shown is the one taking over: draw it above any other.
				[entry->host retain];
				[entry->host removeFromSuperlayer];
				[cwm->root_layer addSublayer:entry->host];
				[entry->host release];
			}
			if (entry->visibility != visibility) {
				COMP_INFO(cwm->c, "Hosted client %u visibility %d -> %d", client_id,
				          (int)entry->visibility, (int)visibility);
			}
			entry->visibility = visibility;
			macos_host_update_service_layer_locked(cwm);
			[CATransaction commit];
			[CATransaction flush];
		}
		pthread_mutex_unlock(&cwm->host_mutex);
	}
	return xret;
}

static void
macos_host_set_session_active(void *ctx, uint32_t client_id, bool active)
{
	struct comp_macos_frontend *cwm = (struct comp_macos_frontend *)ctx;
	pthread_mutex_lock(&cwm->host_mutex);
	struct macos_hosted_layer *entry = macos_host_find_locked(cwm, client_id, false);
	if (entry != NULL) {
		entry->session_active = active;
	}
	pthread_mutex_unlock(&cwm->host_mutex);
}

static void
macos_host_detach(void *ctx, uint32_t client_id)
{
	struct comp_macos_frontend *cwm = (struct comp_macos_frontend *)ctx;
	@autoreleasepool {
		pthread_mutex_lock(&cwm->host_mutex);
		struct macos_hosted_layer *entry = macos_host_find_locked(cwm, client_id, false);
		if (entry != NULL) {
			[CATransaction begin];
			[CATransaction setDisableActions:YES];
			macos_host_remove_locked(entry);
			macos_host_update_service_layer_locked(cwm);
			[CATransaction commit];
			[CATransaction flush];
			COMP_INFO(cwm->c, "Stopped hosting client %u", client_id);
		}
		pthread_mutex_unlock(&cwm->host_mutex);
	}
}

static const struct u_macos_display_host_ops macos_display_host_ops = {
    .attach = macos_host_attach,
    .set_visibility = macos_host_set_visibility,
    .set_session_active = macos_host_set_session_active,
    .detach = macos_host_detach,
};

static void
macos_window_frontend_show(struct comp_macos_frontend *cwm)
{
	NSWindow *window = cwm->window;
	if (cwm->desktop) {
		// An ordinary window that takes the trackpad and keyboard.
		[window setAcceptsMouseMovedEvents:YES];
		[window makeKeyAndOrderFront:nil];
		[window makeFirstResponder:[window contentView]];
		[NSApp activateIgnoringOtherApps:YES];
		[CATransaction flush];
		u_macos_display_host_register(&macos_display_host_ops, cwm);
		cwm->host_registered = true;
		return;
	}
	[window setBackgroundColor:[NSColor blackColor]];
	[window setCollectionBehavior:NSWindowCollectionBehaviorCanJoinAllSpaces |
	                              NSWindowCollectionBehaviorFullScreenAuxiliary |
	                              NSWindowCollectionBehaviorStationary];
	[window setHasShadow:NO];
	[window setHidesOnDeactivate:NO];
	[window setIgnoresMouseEvents:YES];
	[window setLevel:NSMainMenuWindowLevel + 1];
	[window setFrame:[cwm->screen frame] display:YES];
	[window orderFrontRegardless];
	[NSApp activateIgnoringOtherApps:YES];
	[CATransaction flush];

	// The window can now show layers hosted from client processes.
	u_macos_display_host_register(&macos_display_host_ops, cwm);
	cwm->host_registered = true;
}

static void
macos_window_frontend_set_title(struct comp_macos_frontend *cwm, const char *title)
{
	NSString *text = [NSString stringWithUTF8String:title];
	if (cwm->desktop) {
		NSString *help =
		    u_desktop_input_active()
		        ? @" - click to capture; WASD/QE or two fingers move, pointer looks, click triggers, "
		          @"hold Ctrl/Option for the left/right controller, R brings the controllers back, "
		          @"Esc frees the pointer"
		        : @" - click to look, two fingers to move, R resets, Esc frees the pointer";
		text = [text stringByAppendingString:help];
	}
	[cwm->window setTitle:text];
}

static bool
macos_window_frontend_is_visible(struct comp_macos_frontend *cwm)
{
	return [cwm->window isVisible];
}

static void
macos_window_frontend_destroy(struct comp_macos_frontend *cwm)
{
	if (cwm->host_registered) {
		// Waits for any host call in progress.
		u_macos_display_host_unregister(cwm);
		cwm->host_registered = false;
	}
	pthread_mutex_lock(&cwm->host_mutex);
	for (uint32_t i = 0; i < MACOS_MAX_HOSTED_LAYERS; i++) {
		if (cwm->hosted[i].host != nil) {
			macos_host_remove_locked(&cwm->hosted[i]);
		}
	}
	pthread_mutex_unlock(&cwm->host_mutex);

	if (cwm->desktop) {
		[(MonadoDesktopView *)[cwm->window contentView] releasePointer];
		[cwm->window setDelegate:nil];
	}
	[cwm->window orderOut:nil];
	[cwm->window close];
	[cwm->window release];
	cwm->window = nil;
	[cwm->root_layer release];
	cwm->root_layer = nil;
	[cwm->screen release];
	cwm->screen = nil;
}

static const struct macos_frontend_ops macos_window_frontend = {
    .name = "window",
    .create = macos_window_frontend_create,
    .show = macos_window_frontend_show,
    .set_title = macos_window_frontend_set_title,
    .is_visible = macos_window_frontend_is_visible,
    .destroy = macos_window_frontend_destroy,
};


/*
 *
 * Hosted front-end: the presenter runs in a client process and its layer is
 * shown by the service in the headset window.
 *
 * The layer sits in a container on a CAContext; the service shows the context
 * through a CALayerHost (u_macos_display_host). This process's NSApp belongs
 * to the application, so nothing here touches it. Selected when the IPC client
 * passes an owned u_macos_hosted_client. See doc/macos-client-compositor-design.md.
 *
 */

static bool
macos_hosted_frontend_create(struct comp_macos_frontend *cwm)
{
	struct comp_compositor *c = cwm->c;

	if (!comp_macos_remote_layer_supported()) {
		COMP_ERROR(c, "Hosted presentation needs the remote layer API, which is unavailable");
		return false;
	}

	NSScreen *screen = macos_frontend_select_display(cwm);
	if (screen == nil) {
		return false;
	}
	CAMetalLayer *metal_layer = macos_frontend_create_metal_layer(cwm, screen);
	if (metal_layer == nil) {
		return false;
	}
	NSSize size = cwm->size;
	CGRect bounds = CGRectMake(0, 0, size.width, size.height);

	[CATransaction begin];
	[CATransaction setDisableActions:YES];

	// Hidden until the service has unhidden its host layer (arm, then show).
	CALayer *container = [[CALayer alloc] init];
	[container setAnchorPoint:CGPointZero];
	[container setFrame:bounds];
	[container setHidden:YES];
	[container addSublayer:metal_layer];

	CAContext *context = comp_macos_remote_layer_create_context(container);

	[CATransaction commit];
	[CATransaction flush];

	if (context == nil) {
		[container release];
		[metal_layer release];
		COMP_ERROR(c, "Could not create a CAContext for hosted presentation");
		return false;
	}

	xrt_result_t xret = u_macos_hosted_client_attach(cwm->hosted_client, context.contextId);
	if (xret != XRT_SUCCESS) {
		context.layer = nil;
		[context release];
		[container release];
		[metal_layer release];
		COMP_ERROR(c, "The service did not accept the hosted layer (%d)", (int)xret);
		return false;
	}

	cwm->hosted_container = container;
	cwm->hosted_context = context;
	cwm->metal_layer = metal_layer;
	COMP_INFO(c, "Presenting through the service's headset window (CAContext %u)", context.contextId);
	return true;
}

static void
macos_hosted_frontend_show(struct comp_macos_frontend *cwm)
{
	// The service shows this content only while its session is active.
	[CATransaction begin];
	[CATransaction setDisableActions:YES];
	[cwm->hosted_container setHidden:NO];
	[CATransaction commit];
	[CATransaction flush];
}

static void
macos_hosted_frontend_set_title(struct comp_macos_frontend *cwm, const char *title)
{
	// The service owns the window.
	(void)cwm;
	(void)title;
}

static bool
macos_hosted_frontend_is_visible(struct comp_macos_frontend *cwm)
{
	return cwm->hosted_container != nil && ![cwm->hosted_container isHidden];
}

static void
macos_hosted_frontend_destroy(struct comp_macos_frontend *cwm)
{
	if (cwm->hosted_context == nil) {
		return;
	}
	// The service restores its own layer when the host goes.
	u_macos_hosted_client_detach(cwm->hosted_client);
	cwm->hosted_context.layer = nil;
	[cwm->hosted_context release];
	cwm->hosted_context = nil;
	[cwm->hosted_container release];
	cwm->hosted_container = nil;
}

static const struct macos_frontend_ops macos_hosted_frontend = {
    .name = "hosted",
    .create = macos_hosted_frontend_create,
    .show = macos_hosted_frontend_show,
    .set_title = macos_hosted_frontend_set_title,
    .is_visible = macos_hosted_frontend_is_visible,
    .destroy = macos_hosted_frontend_destroy,
};


/*
 *
 * Presenter setup: configures whatever layer the front-end provides.
 *
 */

struct comp_macos_frontend *
comp_macos_frontend_create(struct comp_compositor *c,
                           struct u_macos_hosted_client *client,
                           struct comp_macos_frontend_info *out_info)
{
	struct comp_macos_frontend *frontend = U_TYPED_CALLOC(struct comp_macos_frontend);
	if (frontend == NULL) {
		return NULL;
	}
	if (pthread_mutex_init(&frontend->host_mutex, NULL) != 0) {
		free(frontend);
		return NULL;
	}
	frontend->c = c;
	frontend->hosted_client = client;
	u_macos_hosted_client_reference(client);
	frontend->frontend = client != NULL ? &macos_hosted_frontend : &macos_window_frontend;
	if (!frontend->frontend->create(frontend)) {
		comp_macos_frontend_destroy(&frontend);
		return NULL;
	}
	out_info->metal_layer = frontend->metal_layer;
	out_info->display_id = frontend->display_id;
	out_info->pixel_width = frontend->pixel_width;
	out_info->pixel_height = frontend->pixel_height;
	snprintf(out_info->display_name, sizeof(out_info->display_name), "%s", frontend->display_name);
	return frontend;
}

void
comp_macos_frontend_destroy(struct comp_macos_frontend **frontend_ptr)
{
	struct comp_macos_frontend *frontend = *frontend_ptr;
	if (frontend == NULL) {
		return;
	}
	frontend->frontend->destroy(frontend);
	[frontend->metal_layer release];
	u_macos_hosted_client_release(frontend->hosted_client);
	pthread_mutex_destroy(&frontend->host_mutex);
	free(frontend);
	*frontend_ptr = NULL;
}

void
comp_macos_frontend_show(struct comp_macos_frontend *frontend)
{
	frontend->frontend->show(frontend);
}

void
comp_macos_frontend_set_title(struct comp_macos_frontend *frontend, const char *title)
{
	frontend->frontend->set_title(frontend, title);
}

bool
comp_macos_frontend_is_visible(struct comp_macos_frontend *frontend)
{
	return frontend->frontend->is_visible(frontend);
}

const char *
comp_macos_frontend_name(struct comp_macos_frontend *frontend)
{
	return frontend->frontend->name;
}

uint64_t
comp_macos_frontend_present_ticket(struct comp_macos_frontend *frontend)
{
	return u_macos_hosted_client_present_ticket(frontend->hosted_client);
}

void
comp_macos_frontend_note_presented(struct comp_macos_frontend *frontend, uint64_t ticket)
{
	if (ticket == 0) {
		return;
	}
	MonadoHostedPresentNotification *notification =
	    [[MonadoHostedPresentNotification alloc] initWithClient:frontend->hosted_client ticket:ticket];
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
	  [notification presented];
	});
	[notification release];
}

void
comp_macos_frontend_note_present(struct comp_macos_frontend *frontend, id<MTLDrawable> drawable)
{
	uint64_t ticket = comp_macos_frontend_present_ticket(frontend);
	if (ticket == 0) {
		return;
	}
	// Do not capture frontend: the drawable callback may outlive target teardown.
	MonadoHostedPresentNotification *notification =
	    [[MonadoHostedPresentNotification alloc] initWithClient:frontend->hosted_client ticket:ticket];
	[drawable addPresentedHandler:^(id<MTLDrawable> presented_drawable) {
	  if ([presented_drawable presentedTime] > 0.0) {
		  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		    [notification presented];
		  });
	  }
	}];
	[notification release];
}

bool
comp_macos_frontend_detect(struct comp_compositor *c)
{
	@autoreleasepool {
		if (u_desktop_pose_enabled()) {
			return true;
		}
		enum comp_macos_headset headset = comp_macos_headset_from_xdev(c->xdev);
		if (headset == COMP_MACOS_HEADSET_PSVR) {
			wait_for_psvr_display(c);
		}
		return find_headset_screen(c, headset, false) != nil;
	}
}

bool
comp_macos_frontend_is_desktop(struct comp_macos_frontend *frontend)
{
	return frontend->desktop;
}
