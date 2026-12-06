/* Developer-only entry point for the installed GNOME Online Accounts providers.
 * Never print GError messages: OAuth errors can contain URLs or account data. */
#define GOA_API_IS_SUBJECT_TO_CHANGE
#define GOA_BACKEND_API_IS_SUBJECT_TO_CHANGE
#include <adwaita.h>
#include <goa/goa.h>
#include <goabackend/goabackend.h>
#include <string.h>
#include <stdio.h>

static GoaClient *client;
static GtkWidget *window;
static GtkWidget *status;
static gboolean busy;
static gboolean open_microsoft;
static gboolean
hide_on_close (GtkWindow *window, gpointer data)
{
  gtk_widget_set_visible (GTK_WIDGET (window), FALSE);
  return TRUE;
}
static void
end_session (GtkButton *button, gpointer data)
{
  g_application_quit (G_APPLICATION (data));
}

static void
completed (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GError) error = NULL;
  g_autoptr (GoaObject) object = NULL;
  object = goa_provider_add_account_finish (GOA_PROVIDER (source), result, &error);
  busy = FALSE;
  gtk_label_set_text (GTK_LABEL (status), object ? "Account connected. This private session remains available." :
                      "Sign-in did not complete. The provider or tenant may have denied access.");
  g_print ("sign_in_success=%s\n", object ? "true" : "false");
  if (error)
    {
      g_autofree char *message = g_strdup_printf ("Sign-in did not complete (provider error %d). Tenant consent policies may require administrator approval.", error->code);
      gtk_label_set_text (GTK_LABEL (status), message);
      dprintf (3, "sign_in_error_code=%d\n", error->code);
    }
}

static void
connect_clicked (GtkButton *button, gpointer data)
{
  g_autoptr (GoaProvider) provider = NULL;
  if (busy)
    return;
  provider = goa_provider_get_for_provider_type (data);
  if (!provider)
    return;
  busy = TRUE;
  gtk_label_set_text (GTK_LABEL (status), "Complete sign-in in the container browser. Tenant consent policies apply.");
  goa_provider_add_account (provider, client, window, NULL, completed, NULL);
}
static gboolean
show_microsoft (gpointer data)
{
  connect_clicked (NULL, "ms_graph");
  return G_SOURCE_REMOVE;
}

static void
activate (GtkApplication *app, gpointer data)
{
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 16);
  const char *types[] = { "google", "ms_graph" };
  const char *labels[] = { "Connect Google", "Connect Microsoft work or school" };
  window = gtk_application_window_new (app);
  g_application_hold (G_APPLICATION (app));
  g_signal_connect (window, "close-request", G_CALLBACK (hide_on_close), NULL);
  gtk_window_set_title (GTK_WINDOW (window), "Private container account sign-in");
  gtk_window_set_default_size (GTK_WINDOW (window), 520, 280);
  gtk_widget_set_margin_top (box, 24);
  gtk_widget_set_margin_bottom (box, 24);
  gtk_widget_set_margin_start (box, 24);
  gtk_widget_set_margin_end (box, 24);
  status = gtk_label_new ("Uses the installed GNOME account provider and its normal permissions.\nYour organization may require administrator consent.\nClosing this window keeps the private session running.\nUse End private session only after Calendar checks finish.");
  gtk_label_set_wrap (GTK_LABEL (status), TRUE);
  gtk_box_append (GTK_BOX (box), status);
  for (guint i = 0; i < G_N_ELEMENTS (types); i++)
    {
      g_autoptr (GoaProvider) provider = goa_provider_get_for_provider_type (types[i]);
      GtkWidget *button = gtk_button_new_with_label (labels[i]);
      gtk_widget_set_sensitive (button, provider != NULL);
      g_signal_connect (button, "clicked", G_CALLBACK (connect_clicked), (gpointer) types[i]);
      gtk_box_append (GTK_BOX (box), button);
    }
  GtkWidget *end = gtk_button_new_with_label ("End private session");
  g_signal_connect (end, "clicked", G_CALLBACK (end_session), app);
  gtk_box_append (GTK_BOX (box), end);
  gtk_window_set_child (GTK_WINDOW (window), box);
  gtk_window_present (GTK_WINDOW (window));
  if (open_microsoft) g_idle_add (show_microsoft, NULL);
}

int
main (int argc, char **argv)
{
  g_autoptr (GError) error = NULL;
  g_autoptr (GoaProvider) google = NULL;
  g_autoptr (GoaProvider) microsoft = NULL;
  g_autoptr (GtkApplication) app = NULL;
  gboolean probe = argc == 2 && strcmp (argv[1], "--probe") == 0;
  open_microsoft = argc == 2 && strcmp (argv[1], "--login-microsoft") == 0;
  if (!probe && !open_microsoft && !(argc == 2 && strcmp (argv[1], "--login") == 0))
    return 2;
  google = goa_provider_get_for_provider_type ("google");
  microsoft = goa_provider_get_for_provider_type ("ms_graph");
  g_print ("google_provider_available=%s\nmicrosoft_provider_available=%s\n",
           google ? "true" : "false", microsoft ? "true" : "false");
  client = goa_client_new_sync (NULL, &error);
  g_print ("private_goa_ready=%s\n", client ? "true" : "false");
  if (!client)
    return 1;
  if (probe)
    {
      g_object_unref (client);
      return google && microsoft ? 0 : 1;
    }
  adw_init ();
  app = gtk_application_new ("org.gnome.Calendar.WorkstationLogin", G_APPLICATION_NON_UNIQUE);
  g_signal_connect (app, "activate", G_CALLBACK (activate), NULL);
  int result = g_application_run (G_APPLICATION (app), 1, argv);
  g_object_unref (client);
  return result;
}
