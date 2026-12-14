/* SPDX-License-Identifier: LGPL-2.1-or-later
 * SPDX-FileCopyrightText: Copyright © the xdg-desktop-portal contributors
 */

#include "config.h"

#include <fcntl.h>
#include <sys/mman.h>

#include <glib.h>

#include "xdp-app-info-host-private.h"
#include "xdp-app-info-private.h"
#include "xdp-app-info-snap-private.h"
#include "xdp-sealed-fd.h"
#include "xdp-utils.h"

#define snap_parse_cgroup _xdp_app_info_snap_parse_cgroup_file
#define host_parse_app_id _xdp_app_info_host_parse_app_id_from_unit_name

static void
test_parse_cgroup_unified (void)
{
  char data[] = "0::/user.slice/user-1000.slice/user@1000.service/apps.slice/snap.something.scope\n";
  FILE *f;
  int res;
  gboolean is_snap = FALSE;

  f = fmemopen(data, sizeof(data), "r");

  res = snap_parse_cgroup (f, &is_snap);
  g_assert_cmpint (res, ==, 0);
  g_assert_true (is_snap);
  fclose(f);
}

static void
test_parse_cgroup_freezer (void)
{
  char data[] =
    "12:pids:/user.slice/user-1000.slice/user@1000.service\n"
    "11:perf_event:/\n"
    "10:net_cls,net_prio:/\n"
    "9:cpuset:/\n"
    "8:memory:/user.slice/user-1000.slice/user@1000.service/apps.slice/apps-org.gnome.Terminal.slice/vte-spawn-228ae109-a869-4533-8988-65ea4c10b492.scope\n"
    "7:rdma:/\n"
    "6:devices:/user.slice\n"
    "5:blkio:/user.slice\n"
    "4:hugetlb:/\n"
    "3:freezer:/snap.portal-test\n"
    "2:cpu,cpuacct:/user.slice\n"
    "1:name=systemd:/user.slice/user-1000.slice/user@1000.service/apps.slice/apps-org.gnome.Terminal.slice/vte-spawn-228ae109-a869-4533-8988-65ea4c10b492.scope\n"
    "0::/user.slice/user-1000.slice/user@1000.service/apps.slice/apps-org.gnome.Terminal.slice/vte-spawn-228ae109-a869-4533-8988-65ea4c10b492.scope\n";
  FILE *f;
  int res;
  gboolean is_snap = FALSE;

  f = fmemopen(data, sizeof(data), "r");

  res = snap_parse_cgroup (f, &is_snap);
  g_assert_cmpint (res, ==, 0);
  g_assert_true (is_snap);
  fclose(f);
}

static void
test_parse_cgroup_systemd (void)
{
  char data[] = "1:name=systemd:/user.slice/user-1000.slice/user@1000.service/apps.slice/snap.something.scope\n";
  FILE *f;
  int res;
  gboolean is_snap = FALSE;

  f = fmemopen(data, sizeof(data), "r");

  res = snap_parse_cgroup (f, &is_snap);
  g_assert_cmpint (res, ==, 0);
  g_assert_true (is_snap);
  fclose(f);
}

static void
test_parse_cgroup_not_snap (void)
{
  char data[] =
    "12:pids:/\n"
    "11:perf_event:/\n"
    "10:net_cls,net_prio:/\n"
    "9:cpuset:/\n"
    "8:memory:/\n"
    "7:rdma:/\n"
    "6:devices:/\n"
    "5:blkio:/\n"
    "4:hugetlb:/\n"
    "3:freezer:/\n"
    "2:cpu,cpuacct:/\n"
    "1:name=systemd:/\n"
    "0::/\n";

  FILE *f;
  int res;
  gboolean is_snap = FALSE;

  f = fmemopen(data, sizeof(data), "r");

  res = snap_parse_cgroup (f, &is_snap);
  g_assert_cmpint (res, ==, 0);
  g_assert_false (is_snap);
  fclose(f);
}

static void
test_alternate_doc_path (void)
{
  g_autofree char *path = NULL;

  xdp_set_documents_mountpoint (NULL);

  /* If no documents mount point is set, there is no alternate path */
  path = xdp_get_alternate_document_path ("/whatever", "app-id");
  g_assert_cmpstr (path, ==, NULL);

  xdp_set_documents_mountpoint ("/doc/portal");

  /* Paths outside of the document portal do not have an alternate path */
  path = xdp_get_alternate_document_path ("/whatever", "app-id");
  g_assert_cmpstr (path, ==, NULL);

  /* The doc portal mount point itself does not have an alternate path */
  path = xdp_get_alternate_document_path ("/doc/portal", "app-id");
  g_assert_cmpstr (path, ==, NULL);

  /* Paths under the doc portal mount point have an alternate path */
  path = xdp_get_alternate_document_path ("/doc/portal/foo/bar", "app-id");
  g_assert_cmpstr (path, ==, "/doc/portal/by-app/app-id/foo/bar");

  g_clear_pointer (&path, g_free);
  path = xdp_get_alternate_document_path ("/doc/portal/foo/bar", "second-app");
  g_assert_cmpstr (path, ==, "/doc/portal/by-app/second-app/foo/bar");

  xdp_set_documents_mountpoint (NULL);
}

#if HAVE_LIBSYSTEMD
static void
test_app_id_via_systemd_unit (void)
{
  g_autofree char *app_id = NULL;

  app_id = host_parse_app_id ("app-not-a-well-formed-unit-name");
  g_assert_cmpstr (app_id, ==, "");
  g_clear_pointer (&app_id, g_free);

  app_id = host_parse_app_id ("app-gnome-org.gnome.Evolution\\x2dalarm\\x2dnotify-2437.scope");
  /* Note, this is not Evolution's app ID, because the scope is for a background service */
  g_assert_cmpstr (app_id, ==, "org.gnome.Evolution-alarm-notify");
  g_clear_pointer (&app_id, g_free);

  app_id = host_parse_app_id ("app-gnome-org.gnome.Epiphany-182352.scope");
  g_assert_cmpstr (app_id, ==, "org.gnome.Epiphany");
  g_clear_pointer (&app_id, g_free);

  app_id = host_parse_app_id ("app-glib-spice\\x2dvdagent-1839.scope");
  g_assert_cmpstr (app_id, ==, "spice-vdagent");
  g_clear_pointer (&app_id, g_free);

  app_id = host_parse_app_id ("app-KDE-org.kde.okular@12345.service");
  g_assert_cmpstr (app_id, ==, "org.kde.okular");
  g_clear_pointer (&app_id, g_free);

  app_id = host_parse_app_id ("app-firefox.service");
  g_assert_cmpstr (app_id, ==, "firefox");
  g_clear_pointer (&app_id, g_free);

  app_id = host_parse_app_id ("app-org.kde.amarok.service");
  g_assert_cmpstr (app_id, ==, "org.kde.amarok");
  g_clear_pointer (&app_id, g_free);

  app_id = host_parse_app_id ("app-gnome-org.gnome.SettingsDaemon.DiskUtilityNotify-autostart.service");
  g_assert_cmpstr (app_id, ==, "org.gnome.SettingsDaemon.DiskUtilityNotify");
  g_clear_pointer (&app_id, g_free);

  app_id = host_parse_app_id ("app-gnome-org.gnome.Terminal-92502.slice");
  g_assert_cmpstr (app_id, ==, "org.gnome.Terminal");
  g_clear_pointer (&app_id, g_free);

  app_id = host_parse_app_id ("app-com.obsproject.Studio-d70acc38b5154a3a8b4a60accc4b15f4.scope");
  g_assert_cmpstr (app_id, ==, "com.obsproject.Studio");
  g_clear_pointer (&app_id, g_free);

  app_id = host_parse_app_id ("app-firefox-jcfppqx.scope");
  g_assert_cmpstr (app_id, ==, "firefox");
  g_clear_pointer (&app_id, g_free);

  app_id = host_parse_app_id ("app-gnome-firefox.service");
  g_assert_cmpstr (app_id, ==, "firefox");
  g_clear_pointer (&app_id, g_free);
}
#endif /* HAVE_LIBSYSTEMD */

static void
test_take_memfd (void)
{
  const int required_seals = F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SHRINK;
  g_autoptr(GError) error = NULL;
  g_autoptr(XdpSealedFd) sealed_fd = NULL;
  g_autofd int fd = -1;
  int seals;

  fd = memfd_create ("fully-sealed", MFD_ALLOW_SEALING);
  g_assert_cmpint (fd, >=, 0);
  g_assert_cmpint (fcntl (fd, F_ADD_SEALS, required_seals | F_SEAL_SEAL), ==, 0);
  sealed_fd = xdp_sealed_fd_new_take_memfd (g_steal_fd (&fd), &error);
  g_assert_no_error (error);
  g_assert_nonnull (sealed_fd);
  g_clear_object (&sealed_fd);

  fd = memfd_create ("partially-sealed", MFD_ALLOW_SEALING);
  g_assert_cmpint (fd, >=, 0);
  g_assert_cmpint (fcntl (fd, F_ADD_SEALS, F_SEAL_WRITE), ==, 0);
  sealed_fd = xdp_sealed_fd_new_take_memfd (g_steal_fd (&fd), &error);
  g_assert_no_error (error);
  g_assert_nonnull (sealed_fd);
  seals = fcntl (xdp_sealed_fd_get_fd (sealed_fd), F_GET_SEALS);
  g_assert_cmpint (seals, >=, 0);
  g_assert_cmpint (seals & required_seals, ==, required_seals);
  g_clear_object (&sealed_fd);

  fd = memfd_create ("unsealable", MFD_ALLOW_SEALING);
  g_assert_cmpint (fd, >=, 0);
  g_assert_cmpint (fcntl (fd, F_ADD_SEALS, F_SEAL_SEAL), ==, 0);
  sealed_fd = xdp_sealed_fd_new_take_memfd (g_steal_fd (&fd), &error);
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
  g_assert_null (sealed_fd);
}

static gboolean
validate_at_most_ten (const char  *key,
                      GVariant    *value,
                      GVariant    *options,
                      gpointer     user_data,
                      GError     **error)
{
  if (g_variant_get_uint32 (value) > 10)
    {
      g_set_error (error, XDG_DESKTOP_PORTAL_ERROR,
                   XDG_DESKTOP_PORTAL_ERROR_INVALID_ARGUMENT,
                   "Value too large");
      return FALSE;
    }

  return TRUE;
}

static void
test_filter_options (void)
{
  static XdpOptionKey option_keys[] = {
    { "strict", G_VARIANT_TYPE_UINT32, validate_at_most_ten },
    { "lenient", G_VARIANT_TYPE_UINT32, validate_at_most_ten,
      XDP_OPTION_KEY_FLAGS_DROP_ON_INVALID },
  };
  g_autoptr(GError) error = NULL;
  gboolean ret;
  uint32_t value = 0;

  /* Valid options are passed through, unknown ones are not */
  {
    g_auto(GVariantBuilder) options_builder =
      G_VARIANT_BUILDER_INIT (G_VARIANT_TYPE_VARDICT);
    g_auto(GVariantBuilder) builder =
      G_VARIANT_BUILDER_INIT (G_VARIANT_TYPE_VARDICT);
    g_autoptr(GVariant) options = NULL;
    g_autoptr(GVariant) filtered = NULL;

    g_variant_builder_add (&options_builder, "{sv}", "strict", g_variant_new_uint32 (5));
    g_variant_builder_add (&options_builder, "{sv}", "lenient", g_variant_new_uint32 (5));
    g_variant_builder_add (&options_builder, "{sv}", "unknown", g_variant_new_uint32 (5));
    options = g_variant_builder_end (&options_builder);

    ret = xdp_filter_options (options, &builder, option_keys,
                              G_N_ELEMENTS (option_keys), NULL, &error);
    g_assert_true (ret);
    g_assert_no_error (error);
    filtered = g_variant_builder_end (&builder);
    g_assert_cmpuint (g_variant_n_children (filtered), ==, 2);
    g_assert_true (g_variant_lookup (filtered, "strict", "u", &value));
    g_assert_cmpuint (value, ==, 5);
    g_assert_true (g_variant_lookup (filtered, "lenient", "u", &value));
    g_assert_cmpuint (value, ==, 5);
  }

  /* Invalid strict options are fatal */
  {
    g_auto(GVariantBuilder) options_builder =
      G_VARIANT_BUILDER_INIT (G_VARIANT_TYPE_VARDICT);
    g_auto(GVariantBuilder) builder =
      G_VARIANT_BUILDER_INIT (G_VARIANT_TYPE_VARDICT);
    g_autoptr(GVariant) options = NULL;

    g_variant_builder_add (&options_builder, "{sv}", "strict", g_variant_new_uint32 (11));
    options = g_variant_builder_end (&options_builder);

    ret = xdp_filter_options (options, &builder, option_keys,
                              G_N_ELEMENTS (option_keys), NULL, &error);
    g_assert_false (ret);
    g_assert_error (error, XDG_DESKTOP_PORTAL_ERROR,
                    XDG_DESKTOP_PORTAL_ERROR_INVALID_ARGUMENT);
    g_clear_error (&error);
  }

  /* Wrongly typed strict options are fatal, even without an error
   * destination to silence them. g_variant_lookup_value() returns NULL
   * for wrongly typed values in a{sv} options without an error. */
  {
    g_auto(GVariantBuilder) options_builder =
      G_VARIANT_BUILDER_INIT (G_VARIANT_TYPE_VARDICT);
    g_auto(GVariantBuilder) builder =
      G_VARIANT_BUILDER_INIT (G_VARIANT_TYPE_VARDICT);
    g_autoptr(GVariant) options = NULL;

    g_variant_builder_add (&options_builder, "{sv}", "strict", g_variant_new_string ("not a uint32"));
    options = g_variant_builder_end (&options_builder);

    ret = xdp_filter_options (options, &builder, option_keys,
                              G_N_ELEMENTS (option_keys), NULL, NULL);
    g_assert_false (ret);
  }

  /* Invalid lenient options are dropped and not fatal */
  {
    g_auto(GVariantBuilder) options_builder =
      G_VARIANT_BUILDER_INIT (G_VARIANT_TYPE_VARDICT);
    g_auto(GVariantBuilder) builder =
      G_VARIANT_BUILDER_INIT (G_VARIANT_TYPE_VARDICT);
    g_autoptr(GVariant) options = NULL;
    g_autoptr(GVariant) filtered = NULL;

    g_variant_builder_add (&options_builder, "{sv}", "strict", g_variant_new_uint32 (5));
    g_variant_builder_add (&options_builder, "{sv}", "lenient", g_variant_new_uint32 (11));
    options = g_variant_builder_end (&options_builder);

    ret = xdp_filter_options (options, &builder, option_keys,
                              G_N_ELEMENTS (option_keys), NULL, &error);
    g_assert_true (ret);
    g_assert_no_error (error);
    filtered = g_variant_builder_end (&builder);
    g_assert_cmpuint (g_variant_n_children (filtered), ==, 1);
    g_assert_true (g_variant_lookup (filtered, "strict", "u", &value));
    g_assert_cmpuint (value, ==, 5);
  }

  /* Wrongly typed lenient options are dropped and not fatal */
  {
    g_auto(GVariantBuilder) options_builder =
      G_VARIANT_BUILDER_INIT (G_VARIANT_TYPE_VARDICT);
    g_auto(GVariantBuilder) builder =
      G_VARIANT_BUILDER_INIT (G_VARIANT_TYPE_VARDICT);
    g_autoptr(GVariant) options = NULL;
    g_autoptr(GVariant) filtered = NULL;

    g_variant_builder_add (&options_builder, "{sv}", "strict", g_variant_new_uint32 (5));
    g_variant_builder_add (&options_builder, "{sv}", "lenient", g_variant_new_string ("not a uint32"));
    options = g_variant_builder_end (&options_builder);

    ret = xdp_filter_options (options, &builder, option_keys,
                              G_N_ELEMENTS (option_keys), NULL, &error);
    g_assert_true (ret);
    g_assert_no_error (error);
    filtered = g_variant_builder_end (&builder);
    g_assert_cmpuint (g_variant_n_children (filtered), ==, 1);
    g_assert_true (g_variant_lookup (filtered, "strict", "u", &value));
    g_assert_cmpuint (value, ==, 5);
  }
}

int main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/parse-cgroup/unified", test_parse_cgroup_unified);
  g_test_add_func ("/parse-cgroup/freezer", test_parse_cgroup_freezer);
  g_test_add_func ("/parse-cgroup/systemd", test_parse_cgroup_systemd);
  g_test_add_func ("/parse-cgroup/not-snap", test_parse_cgroup_not_snap);
  g_test_add_func ("/alternate-doc-path", test_alternate_doc_path);
  g_test_add_func ("/sealed-fd/take-memfd", test_take_memfd);
  g_test_add_func ("/filter-options", test_filter_options);
#if HAVE_LIBSYSTEMD
  g_test_add_func ("/app-id-via-systemd-unit", test_app_id_via_systemd_unit);
#endif
  return g_test_run ();
}
