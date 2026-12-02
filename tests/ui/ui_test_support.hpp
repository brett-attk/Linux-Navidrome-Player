#pragma once

// Helpers for UI tests: widget lookup, clicks, main-loop pumping and a
// tripwire for GTK warnings/criticals (layout bugs show up as warnings long
// before they show up as crashes).

#include "fake_http_server.hpp"
#include "minitest.hpp"

#include <gtk/gtk.h>

#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace radio::test::ui {

// GTK/GLib warnings and criticals seen since the last take_gtk_warnings().
std::vector<std::string> take_gtk_warnings();

// Fails the current test if any GTK warning or critical was logged while it
// was alive.
struct NoGtkWarnings {
  NoGtkWarnings() { take_gtk_warnings(); }
  ~NoGtkWarnings() {
    for (const auto& w : take_gtk_warnings()) {
      ::radio::test::fail(__FILE__, __LINE__, "GTK warning: " + w);
    }
  }
};

inline void pump_for(int ms) {
  ::radio::test::pump_until([] { return false; }, ms);
}

inline GtkWidget* find_widget(GtkWidget* root,
                              const std::function<bool(GtkWidget*)>& pred) {
  if (root == nullptr) {
    return nullptr;
  }
  if (pred(root)) {
    return root;
  }
  for (GtkWidget* child = gtk_widget_get_first_child(root); child != nullptr;
       child = gtk_widget_get_next_sibling(child)) {
    if (GtkWidget* hit = find_widget(child, pred)) {
      return hit;
    }
  }
  return nullptr;
}

inline std::vector<GtkWidget*> find_all(GtkWidget* root, GType type) {
  std::vector<GtkWidget*> out;
  std::function<void(GtkWidget*)> walk = [&](GtkWidget* w) {
    if (G_TYPE_CHECK_INSTANCE_TYPE(w, type)) {
      out.push_back(w);
    }
    for (GtkWidget* c = gtk_widget_get_first_child(w); c != nullptr;
         c = gtk_widget_get_next_sibling(c)) {
      walk(c);
    }
  };
  if (root != nullptr) {
    walk(root);
  }
  return out;
}

inline GtkWidget* button_with_label(GtkWidget* root, const std::string& label) {
  return find_widget(root, [&](GtkWidget* w) {
    if (!GTK_IS_BUTTON(w)) {
      return false;
    }
    const char* l = gtk_button_get_label(GTK_BUTTON(w));
    return l != nullptr && label == l;
  });
}

inline GtkWidget* widget_with_tooltip(GtkWidget* root, const std::string& text) {
  return find_widget(root, [&](GtkWidget* w) {
    const char* t = gtk_widget_get_tooltip_text(w);
    return t != nullptr && text == t;
  });
}

inline void click(GtkWidget* button) {
  if (GTK_IS_BUTTON(button)) {
    g_signal_emit_by_name(button, "clicked");
  }
}

// Toplevel windows other than `except`, newest last.
inline std::vector<GtkWindow*> toplevels(GtkWindow* except = nullptr) {
  std::vector<GtkWindow*> out;
  GListModel* list = gtk_window_get_toplevels();
  for (guint i = 0; i < g_list_model_get_n_items(list); ++i) {
    auto* w = GTK_WINDOW(g_list_model_get_item(list, i));
    if (w != except) {
      out.push_back(w);
    }
    g_object_unref(w);
  }
  return out;
}

// A plain window to host a widget under test, sized and shown.
GtkWindow* host_window(GtkWidget* child, int width = 900, int height = 600);
void destroy_window(GtkWindow* window);

}  // namespace radio::test::ui
