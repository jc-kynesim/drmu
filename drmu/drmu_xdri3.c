#include "drmu.h"
#include "drmu_log.h"

#include <fcntl.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/Xlib-xcb.h>
#include <xcb/xcb.h>
#include <xcb/dri3.h>

static int
get_drm_fd(const drmu_log_env_t * const log)
{
   Display * const dpy = XOpenDisplay(NULL);
   xcb_connection_t *c;
   xcb_window_t root;
   const xcb_query_extension_reply_t *extension;
   xcb_dri3_open_cookie_t cookie;
   xcb_dri3_open_reply_t *reply;
   int fd = -1;

   if (dpy == NULL) {
      drmu_debug_log(log, "Failed to open X display");
      return -1;
   }

   c = XGetXCBConnection(dpy);
   root = RootWindow(dpy, DefaultScreen(dpy));

   extension = xcb_get_extension_data(c, &xcb_dri3_id);
   if (!(extension && extension->present)) {
      drmu_debug_log(log, "DRI3 extension not present");
      goto done;
   }

   cookie = xcb_dri3_open(c, root, None);

   reply = xcb_dri3_open_reply(c, cookie, NULL);
   if (!reply) {
      drmu_debug_log(log, "DRI3 open failed");
      goto done;
   }

   if (reply->nfd != 1) {
      drmu_debug_log(log, "DRI3 open: unexpected fd count: %d", reply->nfd);
      free(reply);
      goto done;
   }

   fd = xcb_dri3_open_reply_fds(c, reply)[0];
   free(reply);
   fcntl(fd, F_SETFD, fcntl(fd, F_GETFD) | FD_CLOEXEC);

done:
   // The fd is independent of the X connection so we can close that now
   XCloseDisplay(dpy);
   return fd;
}

drmu_env_t *
drmu_env_new_xdri3(const drmu_log_env_t * const log2)
{
    const struct drmu_log_env_s * const log = (log2 == NULL) ? &drmu_log_env_none : log2;
    const int fd = get_drm_fd(log);

    if (fd == -1) {
        drmu_err_log(log, "Failed to get DRI3 fd");
        return NULL;
    }
    return drmu_env_new_fd(fd, log);
}


