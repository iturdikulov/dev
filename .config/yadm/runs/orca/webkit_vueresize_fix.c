/*
 * webkit_vueresize_fix.c
 *
 * LD_PRELOAD hook against the OrcaSlicer segfault on the Device tab.
 *
 * The Qidi firmware ships Fluidd older than 1.37, and its bundled vue-resize measures an element
 * through a hidden <object type="text/html">: it reads object.contentDocument.defaultView to learn
 * the size of the container. Inside WebKitGTK that forces a synchronous nested document load while
 * the accelerated backing store is being set up, the heap gets corrupted, and the whole process dies
 * with SIGSEGV as soon as the page is shown. Newer Fluidd switched to the native ResizeObserver;
 * firmware pages cannot be patched from the outside, so the hack is defeated from inside the web view.
 *
 * The library interposes webkit_web_view_load_uri, adds a user script to the view's user content
 * manager and forwards the call. The script runs at document start, before any framework code, and
 * turns every object element into a plain div that never fires "load" and exposes no content
 * document. vue-resize's detector therefore stays inert: the page renders, nothing measures through
 * the <object>. Elements sized this way keep their CSS size instead of a measured one — the price of
 * not crashing, and only on Firmware pages, where the detector cannot be replaced with a
 * ResizeObserver from outside the bundle.
 *
 * Only webkit_web_view_load_uri is hooked: the slicer reaches firmware pages through
 * wxWebView::LoadURL. A future switch to load_html/load_request would bypass the fix silently.
 *
 * Built by runs/orca_slicer_gui in the dotfiles repository, which owns the compiler flags. Standalone:
 *   gcc -shared -std=c99 -fPIC -O2 -Wall -Wextra -o webkit_vueresize_fix.so webkit_vueresize_fix.c -ldl
 *
 * Every webkit symbol is resolved with dlsym and nothing but libdl is linked, so the library can be
 * preloaded into a process that does not use WebKit at all — it simply never fires there.
 *
 * Set VR_FIX_LOG=1 to trace hook calls on stderr.
 */

#define _GNU_SOURCE
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void *WebKitWebView;
typedef void *WebKitUserContentManager;
typedef void *WebKitUserScript;

/* enum values of webkit2gtk, mirrored to keep the build free of webkit headers */
#define INJECT_ALL_FRAMES 0
#define INJECT_AT_DOCUMENT_START 0

/* Key holding the "this manager already got the script" mark on the manager object itself. */
static const char MARK_KEY[] = "vr-fix-patched";

/*
 * Replacement for vue-resize's sizing hack.
 *
 * createElement("object") returns a div instead: no nested document, no load event, so the detector
 * built on top of it never reaches the accelerated backing store path that crashes WebKitGTK.
 */
static const char *PATCH_SCRIPT =
    "(function () {"
    "  'use strict';"
    "  var origCreateElement = document.createElement.bind(document);"
    "  document.createElement = function (tag) {"
    "    if (typeof tag !== 'string' || tag.toLowerCase() !== 'object') return origCreateElement(tag);"
    "    var el = origCreateElement('div');"
    "    el.setAttribute('data-vr-shim', '1');"
    "    Object.defineProperty(el, 'contentDocument', { get: function () { return null; } });"
    "    Object.defineProperty(el, 'contentWindow', { get: function () { return null; } });"
    "    var origAddEventListener = el.addEventListener.bind(el);"
    "    el.addEventListener = function (type, fn, opts) {"
    /* the detector waits for "load" to fire; a div never does, so the listener would be dead weight */
    "      if (type === 'load') return;"
    "      return origAddEventListener(type, fn, opts);"
    "    };"
    "    return el;"
    "  };"
    "})();";

typedef WebKitUserContentManager *(*get_ucm_fn)(WebKitWebView *);
typedef WebKitUserScript *(*script_new_fn)(const char *, int, int, const char *const *,
                                           const char *const *);
typedef void (*add_script_fn)(WebKitUserContentManager *, WebKitUserScript *);
typedef void (*unref_fn)(WebKitUserScript *);
typedef void (*load_uri_fn)(WebKitWebView *, const char *);
typedef void *(*get_data_fn)(void *, const char *);
typedef void (*set_data_fn)(void *, const char *, void *);

/*
 * dlsym returns void*, which C99 does not allow to store into a function pointer directly. POSIX
 * guarantees the conversion; memcpy performs it without the aliasing violation a cast would bring.
 */
#define RESOLVE(scope, dst, sym)            \
    do {                                    \
        void *_sym = dlsym(scope, sym);     \
        memcpy(&(dst), &_sym, sizeof(_sym)); \
    } while (0)

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static struct {
    int resolved;
    int warned;
    get_ucm_fn get_ucm;
    script_new_fn script_new;
    add_script_fn add_script;
    unref_fn script_unref;
    get_data_fn get_data;
    set_data_fn set_data;
} api;

static int verbose(void) {
    static int cached = -1;

    if (cached < 0)
        cached = getenv("VR_FIX_LOG") != NULL;
    return cached;
}

/* Resolves once, and only marks the API ready when every symbol it needs is there. */
static void resolve_api(void) {
    if (api.resolved)
        return;

    /* RTLD_NEXT keeps the lookup behind our own interposed symbol, so a second preloaded library
     * that wraps webkit functions cannot hijack the calls we make ourselves. */
    RESOLVE(RTLD_NEXT, api.get_ucm, "webkit_web_view_get_user_content_manager");
    RESOLVE(RTLD_NEXT, api.script_new, "webkit_user_script_new");
    RESOLVE(RTLD_NEXT, api.add_script, "webkit_user_content_manager_add_script");
    RESOLVE(RTLD_NEXT, api.script_unref, "webkit_user_script_unref");
    /* The mark lives on the GObject, so it dies with the manager: no stale pointers, no bookkeeping
     * of our own. Without gobject the script is simply added on every navigation. */
    RESOLVE(RTLD_NEXT, api.get_data, "g_object_get_data");
    RESOLVE(RTLD_NEXT, api.set_data, "g_object_set_data");

    if (api.get_ucm && api.script_new && api.add_script && api.script_unref) {
        api.resolved = 1;
        return;
    }

    if (!api.warned) {
        api.warned = 1;
        fprintf(stderr, "[vr-fix] webkit user content API unavailable, view left unpatched\n");
    }
}

static void inject_script(WebKitWebView *view) {
    WebKitUserContentManager *ucm;
    WebKitUserScript *script;

    pthread_mutex_lock(&lock);

    resolve_api();
    if (!api.resolved) {
        pthread_mutex_unlock(&lock);
        return;
    }

    ucm = api.get_ucm(view);
    if (!ucm) {
        pthread_mutex_unlock(&lock);
        return;
    }

    if (api.get_data && api.set_data && api.get_data(ucm, MARK_KEY)) {
        pthread_mutex_unlock(&lock);
        return;
    }

    script = api.script_new(PATCH_SCRIPT, INJECT_ALL_FRAMES, INJECT_AT_DOCUMENT_START, NULL, NULL);
    if (!script) {
        pthread_mutex_unlock(&lock);
        fprintf(stderr, "[vr-fix] failed to build the user script\n");
        return;
    }

    /* Mark before adding: a re-entrant load_uri on the same thread must not add a second copy. */
    if (api.set_data)
        api.set_data(ucm, MARK_KEY, view);

    api.add_script(ucm, script);
    api.script_unref(script);

    if (verbose())
        fprintf(stderr, "[vr-fix] patch injected into view %p\n", (void *)view);

    pthread_mutex_unlock(&lock);
}

void webkit_web_view_load_uri(WebKitWebView *view, const char *uri) {
    static load_uri_fn real_load_uri = NULL;

    if (!real_load_uri)
        RESOLVE(RTLD_NEXT, real_load_uri, "webkit_web_view_load_uri");

    /* Without the original there is nothing to forward to; returning quietly beats a nullptr call. */
    if (!real_load_uri) {
        fprintf(stderr, "[vr-fix] webkit_web_view_load_uri not found, call dropped\n");
        return;
    }

    if (verbose())
        fprintf(stderr, "[vr-fix] load_uri %p -> %s\n", (void *)view, uri ? uri : "(null)");

    if (view)
        inject_script(view);

    real_load_uri(view, uri);
}
