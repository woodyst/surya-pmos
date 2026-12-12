/*
 * rotar-flotante — botón flotante para rotar la pantalla con el giro bloqueado (como Android).
 *
 * spacewar (2026-11-22), diseño y comprobaciones en docs/GIRO-FLOTANTE.md.
 *
 * Con el giro automático parado (bloqueo interno de phosh), al girar el móvil aparece a los ~1,5 s
 * un botón flotante (gtk4-layer-shell, capa overlay, abajo a la derecha) que aplica la transformación
 * que toca. El bloqueo de giro sigue como estaba.
 *
 * ⚠️ 2026-12-10: era un complemento de phosh (packages/phosh-plugin-rotar) pero phosh/phrog de
 * este móvil crasheaban en bucle alrededor de los complementos (cores con y sin nuestro .so), y
 * un fallo aquí no debe tumblar la sesión: se sacó a un PROCESO PROPIO, servicio de usuario
 * (rotar-flotante.service). Si esto revienta, revienta él solo.
 *
 * Datos (todo comprobado en el móvil, ver docs/GIRO-FLOTANTE.md):
 *  - orientación:  net.hadess.SensorProxy en el bus del SISTEMA (¡no el de sesión!),
 *                  AccelerometerOrientation = normal | left-up | right-up | bottom-up | undefined.
 *                  El proxy SOLO alimenta la propiedad tras ClaimAccelerometer() (phosh lo hace
 *                  igual en src/rotation-manager.c), y llega ~80 s tras el arranque
 *                  (esperar-sensores-adsp.sh): de ahí los reintentos.
 *  - rotación:     org.gnome.Mutter.DisplayConfig GetCurrentState / ApplyMonitorsConfig, que phosh
 *                  sirve en el bus de SESIÓN (phoc). Formato real:
 *                  (u serial, ua((ssss)a(siiddada{sv})a{sv}) monitores, a(iiduba(ssss)a{sv}) lógica,
 *                  a{sv} props) — se navega con get_child_value/iteradores, NUNCA con cadenas de
 *                  formato (un @ de más SEGFAULTABA, y g_variant_get exige formato exacto).
 */

#include <gio/gio.h>
#include <stdarg.h>
#include <gtk/gtk.h>
#include <gtk4-layer-shell.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define ROTAR_ESPERA_MS 1500   /* tiempo mantenido girado antes de enseñar el botón */
#define ROTAR_VIDA_MS   3000   /* el botón se quita solo a los ROTAR_VIDA_MS de aparecerse */
#define ROTAR_MARGEN      24   /* px desde los bordes */
#define ROTAR_BOTON       56   /* px de diámetro del botón */

/* el proxy del sensor tarda ~80 s tras el arranque: reintentos cada 5 s hasta 100 s (holgado) */
#define ROTAR_REINTENTOS  20
#define ROTAR_REINTENTO_S 5

/* ── Estado ────────────────────────────────────────────────────────────────────────────────────────────────────── */

static GDBusConnection *bus = NULL;     /* del sistema: sensor */
static GDBusConnection *mbus = NULL;    /* de sesión: Mutter.DisplayConfig (lo sirve phosh) */
static guint            senal_id = 0;
static guint            timer_id = 0;
static guint            sensor_intentos = 0;
static guint            state_intentos = 0;
static guint            claim_intentos = 0;

/* lo último de GetCurrentState (el monitor primario) */
static guint32 serial = 0;
static gint    mon_x = 0, mon_y = 0;
static gdouble mon_scale = 1.0;
static int     cur_transform = -1;
static char   *connector = NULL;
static char   *mode_id = NULL;
static gboolean have_state = FALSE;

static int target_transform = -1;   /* la que implica la orientación actual del móvil */

static GtkWidget *win = NULL;
static GtkWidget *btn = NULL;

/* orientation (iio-sensor-proxy) → transformación Mutter: 0=NORMAL, 1=90, 2=180, 3=270
 * (el mismo mapeo que match_orientation() de phosh, src/rotation-manager.c) */
static int
map_orientation (const char *o)
{
  if (!g_strcmp0 (o, "normal"))    return 0;
  if (!g_strcmp0 (o, "left-up"))   return 1;
  if (!g_strcmp0 (o, "right-up"))  return 3;
  if (!g_strcmp0 (o, "bottom-up")) return 2;
  return -1;                          /* «undefined» o cualquier otra: no hacer nada */
}

/* el icono apunta hacia donde hay que girar (a la derecha, salvo giro corto hacia la izquierda) */
static const char *
icon_for (int target)
{
  int d;
  if (!have_state || target < 0 || cur_transform < 0)
    return "object-rotate-right-symbolic";
  d = ((target - cur_transform) % 4 + 4) % 4;
  return d == 3 ? "object-rotate-left-symbolic" : "object-rotate-right-symbolic";
}

/* GTK4 (4.24, la de phone) no tiene gtk_widget_set_transform: para girar el icono se usa un
 * widget propio cuyo snapshot rota el contenido -90·t grados alrededor del centro (pedido del
 * usuario: el botón ha de verse derecho con el móvil en su nueva posición). */
#define ROTAR_TYPE_BOTON_GIRADO (rotar_boton_girado_get_type ())
G_DECLARE_FINAL_TYPE (RotarBotonGirado, rotar_boton_girado, ROTAR, BOTON_GIRADO, GtkButton)

struct _RotarBotonGirado
{
  GtkButton parent_instance;
  double    angulo;   /* grados, en sentido antihorario negativo = horario */
};

G_DEFINE_TYPE (RotarBotonGirado, rotar_boton_girado, GTK_TYPE_BUTTON)

static void
rotar_boton_girado_snapshot (GtkWidget *widget, GtkSnapshot *snapshot)
{
  RotarBotonGirado *self = ROTAR_BOTON_GIRADO (widget);
  graphene_rect_t r;
  graphene_point_t c;

  if (!gtk_widget_compute_bounds (widget, widget, &r))
    return;

  if (self->angulo != 0.0)
  {
    c.x = r.origin.x + r.size.width / 2.0;
    c.y = r.origin.y + r.size.height / 2.0;
    gtk_snapshot_translate (snapshot, &c);
    gtk_snapshot_rotate (snapshot, (float) self->angulo);
    c.x = -c.x;
    c.y = -c.y;
    gtk_snapshot_translate (snapshot, &c);
  }
  GTK_WIDGET_CLASS (rotar_boton_girado_parent_class)->snapshot (widget, snapshot);
}

static void
rotar_boton_girado_class_init (RotarBotonGiradoClass *klass)
{
  GtkWidgetClass *wc = GTK_WIDGET_CLASS (klass);
  wc->snapshot = rotar_boton_girado_snapshot;
}

static void
rotar_boton_girado_init (RotarBotonGirado *self)
{
  self->angulo = 0.0;
}

static void hide_window (void);
static void hide_window_con_motivo (const char *motivo);
static void show_window (void);
static void get_orientation (void);
static void refresh_state (void);
static void evaluate (void);

/* ⚠️ 2026-12-10: bajo el servicio, g_info no dejaba rastro visible (ni journal ni stdout con el
 * drop-in de append), y depurar a ciegas no porta: TODA la traza va además a
 * /tmp/rotar-flotante.log (línea a línea, sin buffering). */
#define ROTAR_TRAZAS 0

#if ROTAR_TRAZAS
static void
trace (const char *fmt, ...) G_GNUC_PRINTF (1, 2);
#endif

/* ⚠️ 2026-12-10: las trazas SERVÍAN para depurar a ciegas (sensor, estado, anclaje, apply) y
 * están todas puestas en su sitio; ahora que funciona, se APAGAN con el interruptor ROTAR_TRAZAS
 * (arriba) para no llenar /tmp. Para volver a encenderlas: cambiarlo a 1 y recompilar
 * (INSTALAR=si sh scripts/99-giro-flotante.sh). Los g_warning de error SÍ se quedan siempre. */
#if ROTAR_TRAZAS
static void
trace (const char *fmt, ...)
{
  static FILE *lf = NULL;
  va_list ap;

  if (!lf)
    lf = fopen ("/tmp/rotar-flotante.log", "a");
  va_start (ap, fmt);
  if (lf)
  {
    vfprintf (lf, fmt, ap);
    fputc ('\n', lf);
    fflush (lf);
  }
  va_end (ap);
  va_start (ap, fmt);
  g_logv ("rotar-flotante", G_LOG_LEVEL_INFO, fmt, ap);
  va_end (ap);
}
#else
#define trace(...) ((void) 0)
#endif

/* ── D-Bus: rotación (org.gnome.Mutter.DisplayConfig, bus de sesión) ───────────────────────────────────────────── */

/* Un monitor: ((ssss) a(siiddada{sv}) a{sv}) — ⚠️ el spec (ssss) va ANIDADO como hijo 0
 * (3 hijos: spec, modos, props), NO plano (6): lo sacado del tipo real que devuelve phosh,
 * «ua((ssss)a(siiddada{sv})a{sv})a(iiduba(ssss)a{sv})a{sv}». Devuelve el modo «is-current»
 * si el conector casa. */
static char *
try_monitor (GVariant *m, const char *conn)
{
  char *found = NULL;

  /* hijo 0 = (ssss): connector, vendor, product, serial */
  GVariant *spec = g_variant_get_child_value (m, 0);
  g_autofree char *c = g_variant_dup_string (g_variant_get_child_value (spec, 0), NULL);
  g_variant_unref (spec);
  if (g_strcmp0 (c, conn))
    return NULL;

  GVariant *modes = g_variant_get_child_value (m, 1);   /* a(siiddada{sv}) */
  GVariantIter mit;
  GVariant *mv;
  g_variant_iter_init (&mit, modes);
  while ((mv = g_variant_iter_next_value (&mit)))
  {
    /* 0: nombre, 4: escala preferida, 6: props (is-current) */
    g_autofree char *name = g_variant_dup_string (g_variant_get_child_value (mv, 0), NULL);
    GVariant *props = g_variant_get_child_value (mv, 6);
    GVariant *cur = g_variant_lookup_value (props, "is-current", G_VARIANT_TYPE_BOOLEAN);
    if (cur && g_variant_get_boolean (cur))
      found = g_strdup (name);
    g_variant_unref (cur);
    g_variant_unref (props);
    g_variant_unref (mv);
    if (found)
      break;
  }
  g_variant_unref (modes);
  return found;
}

/* Busca el modo «is-current» del conector; los monitores son un array PLANO de
 * ((ssss) a(siiddada{sv}) a{sv}) (un elemento por conector). */
static char *
find_current_mode (GVariant *monitors, const char *conn)
{
  GVariantIter it;
  GVariant *m;
  char *found = NULL;

  g_variant_iter_init (&it, monitors);
  while ((m = g_variant_iter_next_value (&it)))
  {
    found = try_monitor (m, conn);
    g_variant_unref (m);
    if (found)
      break;
  }
  return found;
}

static gboolean
parse_current_state (GVariant *reply)
{
  /* reply = (u serial, a(…) monitores, a(…) lógica, a{sv} propiedades) */
  GVariant *serial_v = g_variant_get_child_value (reply, 0);
  GVariant *monitors = g_variant_get_child_value (reply, 1);
  GVariant *logical  = g_variant_get_child_value (reply, 2);
  g_variant_get (serial_v, "u", &serial);
  g_variant_unref (serial_v);

  GVariantIter it;
  GVariant *lm;
  gboolean found = FALSE;
  gboolean first_connected = FALSE;

  g_variant_iter_init (&it, logical);
  while ((lm = g_variant_iter_next_value (&it)))
  {
    /* (i i d u b a(ssss) a{sv}): x, y, escala, transformación, primary, monitores, props.
     * ⚠️ campo a campo con get_child_value: g_variant_get exige que el formato CASEE EXACTO con
     * el tipo del valor («(iidub)» NO vale para «(iiduba(ssss)a{sv})» y assertion + sin datos). */
    gint x = 0, y = 0;
    gdouble scale = 1.0;
    guint32 tr = 0;
    gboolean primary = FALSE;
    g_variant_get_child (lm, 0, "i", &x);
    g_variant_get_child (lm, 1, "i", &y);
    g_variant_get_child (lm, 2, "d", &scale);
    g_variant_get_child (lm, 3, "u", &tr);
    g_variant_get_child (lm, 4, "b", &primary);

    /* ⚠️ 2026-12-11: además del primario aceptamos el primer monitor CONECTADO con modo
     * «is-current» (fallback: phosh puede aún no marcar el primario al arrancar y el
     * GetCurrentState de antes contestaba «sin monitor primario» → servicio mudo). */
    if (primary || first_connected == NULL)
    {
      GVariant *specs = g_variant_get_child_value (lm, 5);   /* a(ssss) */
      if (!g_variant_is_of_type (specs, G_VARIANT_TYPE ("a(ssss)")) ||
          g_variant_n_children (specs) == 0)
      {
        g_variant_unref (specs);
        g_variant_unref (lm);
        continue;
      }
      GVariant *spec = g_variant_get_child_value (specs, 0);
      g_autofree char *c = g_variant_dup_string (g_variant_get_child_value (spec, 0), NULL);
      char *mode = find_current_mode (monitors, c);
      if (!mode)
        g_warning ("rotar: monitor «%s» sin modo «is-current»", c);
      else
      {
        g_free (connector);
        g_free (mode_id);
        connector = g_strdup (c);
        mode_id = mode;
        mon_x = x;
        mon_y = y;
        mon_scale = scale;
        cur_transform = (int) tr;
        have_state = TRUE;
        found = TRUE;
        if (primary)
          first_connected = TRUE;   /* el primario cuenta como «tenemos uno» */
      }
      g_variant_unref (spec);
      g_variant_unref (specs);
    }
    g_variant_unref (lm);
    if (found)
      break;
  }

  if (!found)
    g_warning ("rotar: GetCurrentState sin monitor con modo actual");
  g_variant_unref (monitors);
  g_variant_unref (logical);
  return found;
}

static gboolean refresh_state_idle (gpointer data);

/* ⚠️ 2026-12-10: phosh NO refleja en GetCurrentState la transformación que acaba de aplicar por
 * ApplyMonitorsConfig (comprobado varias veces: seguía informando la vieja). Así que la
 * transformación APLICADA manda HASTA EL PRÓXIMO APPLY — no hay «gracia» que caduque: al volver a
 * fiarse del GetCurrentState, cur_transform caía al valor rancio y el botón se anclaba/rotaba
 * como si la pantalla no estuviera girada (posición y giro equivocados en el segundo giro).
 * Si phosh llegara a reflejarlo algún día, el override se autodetiene (los valores coincidirían). */
static int applied_transform = -1;

static void
on_apply_done (GObject *src, GAsyncResult *res, gpointer user_data)
{
  (void) src; (void) user_data;
  g_autoptr (GError) err = NULL;
  g_dbus_connection_call_finish (G_DBUS_CONNECTION (src), res, &err);
  if (err)
  {
    trace ("ApplyMonitorsConfig RECHAZADO: %s", err->message);
    return;
  }
  trace ("ApplyMonitorsConfig aceptado");
  if (target_transform >= 0)
  {
    applied_transform = target_transform;
    cur_transform = target_transform;
    trace ("pantalla asumida en transformación %d (manda hasta el próximo apply)",
           target_transform);
  }
  /* ⚠️ 2026-12-10: el refresco tenía que llegar DESPUÉS de que phosh aplique el giro; con 1,5 s
   * aún informaba el estado viejo (y el serial viejo), el override lo enmascaraba pero el pulso
   * siguiente salía con «stale information» y la pantalla se quedaba desincronizada. Con 3 s se
   * levanta el estado entero de nuevo (serial incluido) y evaluate() recalcula con lo que haya. */
  g_timeout_add (3000, (GSourceFunc) refresh_state_idle, NULL);
}

static void
do_apply (void)
{
  if (!have_state || target_transform < 0)
    return;

  /* Una config lógica igual a la actual pero con la transformación nueva */
  GVariantBuilder mprops, monitors, logical, props;
  g_variant_builder_init (&mprops, G_VARIANT_TYPE ("a{sv}"));
  g_variant_builder_init (&monitors, G_VARIANT_TYPE ("a(ssa{sv})"));
  g_variant_builder_init (&logical, G_VARIANT_TYPE ("a(iiduba(ssa{sv}))"));
  g_variant_builder_init (&props, G_VARIANT_TYPE ("a{sv}"));

  g_variant_builder_add (&monitors, "(ssa{sv})", connector, mode_id, &mprops);
  g_variant_builder_add (&logical, "(iiduba(ssa{sv}))",
                         mon_x, mon_y, mon_scale,
                         (guint32) target_transform, TRUE, &monitors);

  /* ApplyMonitorsConfig(serial, method, configs, properties). phosh lo atiende en
   * src/monitor-manager.c: exige el serial vigente y la sesión sin bloquear, y SOLO aplica la
   * configuración si el método es PERSISTENT. ⚠️ 2026-12-10: el enum de phosh (igual que el de
   * Mutter) es VERIFY=0, TEMPORARY=1, PERSISTENT=2 — no 0/1 como cabría esperar. Pasando 1 la
   * llamada se acepta y NO hace nada (visto: «ApplyMonitorsConfig aceptado» y la transformación
   * seguía igual en el GetCurrentState siguiente). */
  trace ("PULSADO: aplico transformación %d (de %d), serial %u, %s %s",
         target_transform, cur_transform, serial, connector, mode_id);
  g_dbus_connection_call (mbus,
                          "org.gnome.Mutter.DisplayConfig",
                          "/org/gnome/Mutter/DisplayConfig",
                          "org.gnome.Mutter.DisplayConfig",
                          "ApplyMonitorsConfig",
                          g_variant_new ("(uua(iiduba(ssa{sv}))a{sv})",
                                         serial, (guint32) 2, &logical, &props),
                          NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL,
                          on_apply_done, NULL);
}

static gboolean
refresh_state_idle (gpointer data)
{
  (void) data;
  refresh_state ();
  return G_SOURCE_REMOVE;
}

static gboolean
on_retry_state (gpointer data)
{
  (void) data;
  refresh_state ();
  return G_SOURCE_REMOVE;
}

static void
on_get_state (GObject *src, GAsyncResult *res, gpointer user_data)
{
  (void) user_data;
  g_autoptr (GVariant) reply = NULL;
  g_autoptr (GError) err = NULL;

  reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (src), res, &err);
  if (err)
  {
    if (state_intentos++ < ROTAR_REINTENTOS)
    {
      g_debug ("rotar: GetCurrentState aún no (%s); reintento en %d s",
               err->message, ROTAR_REINTENTO_S);
      g_timeout_add_seconds (ROTAR_REINTENTO_S, on_retry_state, NULL);
    }
    else
      g_warning ("rotar: GetCurrentState falló: %s", err->message);
    return;
  }
  if (!parse_current_state (reply))
  {
    /* ⚠️ 2026-12-11: phosh puede contestar GetCurrentState ANTES de tener monitor primario
     * (arranque): sin reintento el servicio se quedaba mudo para siempre (cur_transform = -1
     * y evaluate() no hacía nada). Reintentamos como con el error de D-Bus. */
    if (state_intentos++ < ROTAR_REINTENTOS)
    {
      g_debug ("rotar: GetCurrentState sin monitor primario; reintento en %d s",
               ROTAR_REINTENTO_S);
      g_timeout_add_seconds (ROTAR_REINTENTO_S, on_retry_state, NULL);
    }
    return;
  }
  state_intentos = 0;
  {
    if (applied_transform >= 0 && cur_transform != applied_transform)
    {
      g_autofree char *msg = g_strdup_printf (
        "GetCurrentState dice %d pero acabo de aplicar %d: mando lo aplicado (phosh aún no lo refleja)",
        cur_transform, applied_transform);
      trace ("%s", msg);
      cur_transform = applied_transform;
    }
    trace ("estado de pantalla: transformación %d (serial %u, %s %s)",
           cur_transform, serial, connector, mode_id);
    evaluate ();   /* el estado recién leído puede hacer que toque enseñar/esconder el botón */
  }
}

static void
refresh_state (void)
{
  g_dbus_connection_call (mbus,
                          "org.gnome.Mutter.DisplayConfig",
                          "/org/gnome/Mutter/DisplayConfig",
                          "org.gnome.Mutter.DisplayConfig",
                          "GetCurrentState",
                          NULL, NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL,
                          on_get_state, NULL);
}

/* ── Lógica de orientación ─────────────────────────────────────────────────────────────────────────────────────── */

static guint vida_id = 0;
static gboolean on_show_timer (gpointer data);

static gboolean
on_hide_timer (gpointer data)
{
  (void) data;
  vida_id = 0;
  hide_window_con_motivo ("pasaron 3 s");
  /* se queda quitado: volverá a salir solo si la orientación CAMBIA a otra distinta de la
   * pantalla (pedido del usuario: sale 3 s, se quita, y el «ya salió» se resetea al volver a la
   * orientación de la pantalla; girar de nuevo lo vuelve a traer) */
  return G_SOURCE_REMOVE;
}

static gboolean
on_show_timer (gpointer data)
{
  (void) data;
  timer_id = 0;
  if (!have_state || target_transform < 0 || target_transform == cur_transform)
  {
    hide_window_con_motivo ("ya no hace falta");
    return G_SOURCE_REMOVE;
  }
  trace ("GIRO: pantalla en transformación %d, móvil en %d → lanzo botón (3 s)",
         cur_transform, target_transform);
  show_window ();
  /* se quita solo a los ROTAR_VIDA_MS. El móvil MAYÚSCULAMENTE mantenido girado NO genera otra
   * señal del sensor (solo avisa al cambiar), así que un temporizador periódico reevalúa y lo
   * vuelve a enseñar: el botón parpadea cada ROTAR_VIDA_MS mientras la orientación difiera. */
  if (vida_id)
    g_source_remove (vida_id);
  vida_id = g_timeout_add (ROTAR_VIDA_MS, on_hide_timer, NULL);
  return G_SOURCE_REMOVE;
}

static void
evaluate (void)
{
  if (target_transform < 0 || !have_state)
    return;

  if (target_transform == cur_transform)
  {
    /* la pantalla ya está como el móvil (o el automático giró): quitar el botón */
    if (timer_id)
    {
      g_source_remove (timer_id);
      timer_id = 0;
    }
    if (vida_id)
    {
      g_source_remove (vida_id);
      vida_id = 0;
    }
    hide_window_con_motivo ("el móvil coincide con la pantalla (estado reseteado)");
    return;
  }

  /* Orientado de otra forma que la pantalla. Con el giro automático activo phosh habría girado
   * en ~200 ms y esto se resolvería solo; si a los ROTAR_ESPERA_MS sigue distinto, el botón. */
  if (timer_id == 0)
    timer_id = g_timeout_add (ROTAR_ESPERA_MS, on_show_timer, NULL);
  else if (win && gtk_widget_get_visible (win))
    gtk_button_set_icon_name (GTK_BUTTON (btn), icon_for (target_transform));
}

static void
handle_orientation (const char *o)
{
  int t = map_orientation (o);
  if (t < 0 || t == target_transform)
    return;
  target_transform = t;
  trace ("sensor: orientación «%s» = transformación %d (pantalla ahora en %d)",
         o, t, cur_transform);
  evaluate ();
}

/* ── D-Bus: orientación (net.hadess.SensorProxy, bus del sistema) ──────────────────────────────────────────────── */

static void
on_props_changed (GDBusConnection *conn, const char *sender, const char *path,
                  const char *interface, const char *signal, GVariant *params,
                  gpointer user_data)
{
  (void) conn; (void) sender; (void) path; (void) interface; (void) signal;
  (void) user_data;
  /* ⚠️ 2026-12-10: g_variant_get(casea exacto) revienta aquí: el tipo del signal es
   * (sa{sv}as) PERO con los a{sv}/as como children (los «v» y «s» de dentro también cuentan para
   * el match), y cualquier desajuste en un formato largo hace GLib-CRITICAL + doble unref. Se
   * navega con get_child_value: 0 interfaz, 1 propiedades, 2 invalidados. */
  GVariant *props = g_variant_get_child_value (params, 1);
  if (props && g_variant_is_of_type (props, G_VARIANT_TYPE ("a{sv}")))
  {
    GVariant *v = g_variant_lookup_value (props, "AccelerometerOrientation",
                                          G_VARIANT_TYPE_STRING);
    if (v)
      handle_orientation (g_variant_get_string (v, NULL));
    g_clear_pointer (&v, g_variant_unref);
  }
  g_clear_pointer (&props, g_variant_unref);
}

static gboolean
on_retry_orientation (gpointer data)
{
  (void) data;
  get_orientation ();
  return G_SOURCE_REMOVE;
}

static void
on_get_orientation (GObject *src, GAsyncResult *res, gpointer user_data)
{
  (void) user_data;
  g_autoptr (GVariant) reply = NULL;
  g_autoptr (GError) err = NULL;
  g_autoptr (GVariant) v = NULL;

  reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (src), res, &err);
  if (err)
  {
    if (sensor_intentos++ < ROTAR_REINTENTOS)
    {
      g_debug ("rotar: aún no hay SensorProxy (%s); reintento en %d s",
               err->message, ROTAR_REINTENTO_S);
      g_timeout_add_seconds (ROTAR_REINTENTO_S, on_retry_orientation, NULL);
    }
    else
      g_warning ("rotar: no puedo leer AccelerometerOrientation: %s", err->message);
    return;
  }
  sensor_intentos = 0;
  g_variant_get (reply, "(v)", &v);
  if (v && g_variant_is_of_type (v, G_VARIANT_TYPE_STRING))
    handle_orientation (g_variant_get_string (v, NULL));
}

static void
claim_orientation (void);

static gboolean
on_retry_claim (gpointer data)
{
  (void) data;
  claim_orientation ();
  return G_SOURCE_REMOVE;
}

static void
on_claimed (GObject *src, GAsyncResult *res, gpointer user_data)
{
  (void) src; (void) user_data;
  g_autoptr (GError) err = NULL;
  g_dbus_connection_call_finish (G_DBUS_CONNECTION (src), res, &err);
  if (err)
  {
    if (claim_intentos++ < ROTAR_REINTENTOS)
      g_timeout_add_seconds (ROTAR_REINTENTO_S, on_retry_claim, NULL);
    else
      g_warning ("rotar: no puedo reclamar el acelerómetro: %s", err->message);
  }
  else
    g_debug ("rotar: acelerómetro reclamado (iio-sensor-proxy solo lo alimenta con dueño)");
}

static void
claim_orientation (void)
{
  /* iio-sensor-proxy NO alimenta AccelerometerOrientation hasta que alguien llama a
   * ClaimAccelerometer() (phosh lo reclama mientras el giro automático está activo; ver
   * src/rotation-manager.c). Sin reclamar, la propiedad se queda quieta para siempre. */
  g_dbus_connection_call (bus,
                          "net.hadess.SensorProxy",
                          "/net/hadess/SensorProxy",
                          "net.hadess.SensorProxy",
                          "ClaimAccelerometer",
                          NULL, NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL,
                          on_claimed, NULL);
}

static void
subscribe_orientation (void)
{
  /* g_dbus_connection_signal_subscribe (connection, sender, INTERFACE, OBJECT_PATH, signal_name,
   * arg0-filter, flags, callback, user_data, user_data_free_func); devuelve el id.
   * ⚠️ 2026-12-10: la INTERFAZ va 3ª y el object_path 4º (al revés, GLib suelta una assertion y
   * la suscripción no agarra — visto varias veces en phone). */
  /* ⚠️ 2026-12-10, dos lecciones de phone:
   *  · orden REAL (gdbusconnection.h): (connection, sender, interface_name, MEMBER,
   *    OBJECT_PATH, arg0, …) — el miembro va ANTES del object_path; cruzados, GLib suelta una
   *    assertion y la suscripción no agarra (id=0).
   *  · el arg0-filter casa con el PRIMER ARGUMENTO de la señal, que en PropertiesChanged es el
   *    nombre de la INTERFAZ del objeto (aquí «net.hadess.SensorProxy»), NO el de la propiedad.
   *    Filtrando por «AccelerometerOrientation» se descartaba TODO (el botón nunca salía: la
   *    señal ni llegaba). Se filtra por la interfaz y la propiedad se mira en el callback. */
  if (senal_id == 0)
    senal_id = g_dbus_connection_signal_subscribe (bus,
                                                   "net.hadess.SensorProxy",
                                                   "org.freedesktop.DBus.Properties",
                                                   "PropertiesChanged",
                                                   "/net/hadess/SensorProxy",
                                                   "net.hadess.SensorProxy",
                                                   G_DBUS_SIGNAL_FLAGS_NONE,
                                                   on_props_changed, NULL, NULL);

  claim_orientation ();
  get_orientation ();
}

static void
get_orientation (void)
{
  g_dbus_connection_call (bus,
                          "net.hadess.SensorProxy",
                          "/net/hadess/SensorProxy",
                          "org.freedesktop.DBus.Properties",
                          "Get",
                          g_variant_new ("(ss)",
                                         "net.hadess.SensorProxy",
                                         "AccelerometerOrientation"),
                          NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL,
                          on_get_orientation, NULL);
}

/* ── Ventana flotante ──────────────────────────────────────────────────────────────────────────────────────────── */

static void
on_clicked (GtkButton *button, gpointer data)
{
  (void) button; (void) data;
  do_apply ();
  hide_window_con_motivo ("pulsado");
  /* phosh puede tardar un poco en aplicar y el serial cambia: re-levantar estado */
  refresh_state ();
}

/* Ancla el botón en la esquina de la pantalla que, TRAS el giro objetivo, queda abajo-derecha,
 * y lo rota en sentido contrario para que se vea derecho cuando el móvil esté en su nueva
 * posición (pedido del usuario, 2026-12-10). Todo según target_transform (la transformación que
 * va a quedar), NO la actual: mientras el botón espera, la pantalla aún está en la vieja.
 *
 * phosh transform 1 (90) rota el contenido 90° en sentido antihorario, así que el borde que
 * queda abajo-derecha tras ese giro es el IZQUIERDA-ABAJO de la pantalla (verificado en phone
 * con el usuario: «giro a horizontal → el botón ha de salir izquierda-abajo»). */
static void
anclar_esquina (void)
{
  if (!win)
    return;

  int tgt = (target_transform >= 0 ? target_transform : cur_transform);
  if (tgt < 0)
    tgt = 0;
  tgt = ((tgt % 4) + 4) % 4;

  /* ⚠️ 2026-12-10: lo que manda NO es la transformación objetivo sino el giro RELATIVO
   * delta = objetivo − actual: la esquina que acaba abajo-derecha tras girar es la de la
   * pantalla ACTUAL rotada delta pasos en sentido horario (phosh gira el contenido en sentido
   * horario, verificado con el usuario). Con la pantalla ya girada y volviendo a vertical
   * (objetivo 0) anclaba «abajo-derecha» a secas y salía en la esquina equivocada.
   *   delta 0 → abajo-derecha | 1 → arriba-derecha | 2 → arriba-izquierda | 3 → abajo-izquierda */
  int cur = cur_transform < 0 ? 0 : ((cur_transform % 4) + 4) % 4;
  int t = ((tgt - cur) % 4 + 4) % 4;

  gtk_layer_set_anchor (GTK_WINDOW (win), GTK_LAYER_SHELL_EDGE_BOTTOM, FALSE);
  gtk_layer_set_anchor (GTK_WINDOW (win), GTK_LAYER_SHELL_EDGE_TOP, FALSE);
  gtk_layer_set_anchor (GTK_WINDOW (win), GTK_LAYER_SHELL_EDGE_LEFT, FALSE);
  gtk_layer_set_anchor (GTK_WINDOW (win), GTK_LAYER_SHELL_EDGE_RIGHT, FALSE);
  gtk_layer_set_margin (GTK_WINDOW (win), GTK_LAYER_SHELL_EDGE_BOTTOM, 0);
  gtk_layer_set_margin (GTK_WINDOW (win), GTK_LAYER_SHELL_EDGE_TOP, 0);
  gtk_layer_set_margin (GTK_WINDOW (win), GTK_LAYER_SHELL_EDGE_LEFT, 0);
  gtk_layer_set_margin (GTK_WINDOW (win), GTK_LAYER_SHELL_EDGE_RIGHT, 0);

  switch (t)
  {
  case 0:   /* sin giro: derecha-abajo */
    gtk_layer_set_anchor (GTK_WINDOW (win), GTK_LAYER_SHELL_EDGE_BOTTOM, TRUE);
    gtk_layer_set_anchor (GTK_WINDOW (win), GTK_LAYER_SHELL_EDGE_RIGHT, TRUE);
    gtk_layer_set_margin (GTK_WINDOW (win), GTK_LAYER_SHELL_EDGE_BOTTOM, ROTAR_MARGEN);
    gtk_layer_set_margin (GTK_WINDOW (win), GTK_LAYER_SHELL_EDGE_RIGHT, ROTAR_MARGEN);
    break;
  case 1:   /* delta 90 en sentido horario: ARRIBA-DERECHA acaba abajo-derecha */
    gtk_layer_set_anchor (GTK_WINDOW (win), GTK_LAYER_SHELL_EDGE_TOP, TRUE);
    gtk_layer_set_anchor (GTK_WINDOW (win), GTK_LAYER_SHELL_EDGE_RIGHT, TRUE);
    gtk_layer_set_margin (GTK_WINDOW (win), GTK_LAYER_SHELL_EDGE_TOP, ROTAR_MARGEN);
    gtk_layer_set_margin (GTK_WINDOW (win), GTK_LAYER_SHELL_EDGE_RIGHT, ROTAR_MARGEN);
    break;
  case 2:   /* delta 180: ARRIBA-IZQUIERDA acaba abajo-derecha */
    gtk_layer_set_anchor (GTK_WINDOW (win), GTK_LAYER_SHELL_EDGE_TOP, TRUE);
    gtk_layer_set_anchor (GTK_WINDOW (win), GTK_LAYER_SHELL_EDGE_LEFT, TRUE);
    gtk_layer_set_margin (GTK_WINDOW (win), GTK_LAYER_SHELL_EDGE_TOP, ROTAR_MARGEN);
    gtk_layer_set_margin (GTK_WINDOW (win), GTK_LAYER_SHELL_EDGE_LEFT, ROTAR_MARGEN);
    break;
  default:  /* delta 270: IZQUIERDA-ABAJO acaba abajo-derecha */
    gtk_layer_set_anchor (GTK_WINDOW (win), GTK_LAYER_SHELL_EDGE_LEFT, TRUE);
    gtk_layer_set_anchor (GTK_WINDOW (win), GTK_LAYER_SHELL_EDGE_BOTTOM, TRUE);
    gtk_layer_set_margin (GTK_WINDOW (win), GTK_LAYER_SHELL_EDGE_LEFT, ROTAR_MARGEN);
    gtk_layer_set_margin (GTK_WINDOW (win), GTK_LAYER_SHELL_EDGE_BOTTOM, ROTAR_MARGEN);
    break;
  }

  /* el icono gira en sentido contrario al giro objetivo para verse derecho con el móvil ya
   * girado (pedido del usuario) */
  if (ROTAR_IS_BOTON_GIRADO (btn))
  {
    ROTAR_BOTON_GIRADO (btn)->angulo = -90.0 * t;
    gtk_widget_queue_draw (btn);
  }

  trace ("botón anclado: actual %d → objetivo %d (delta %d, esquina %d; icono %d°)",
         cur, tgt, t, t, -90 * tgt);
}

static void
ensure_window (void)
{
  /* fondo transparente en toda la ventana y en el botón: solo se ve el icono sobre la
   * aplicación (pedido del usuario, 2026-12-10). El icono lleva su propia sombra sutil para no
   * perderse en fondos claros. */
  static const char *css =
    "window, .rotar-botondo { background: transparent; }\n"
    ".rotar-botondo { border-radius: 9999px; min-width: 56px; min-height: 56px;"
    " padding: 0; border: none; box-shadow: none; }\n"
    ".rotar-botondo image { color: white; text-shadow: 0 1px 3px rgba(0,0,0,0.8); }\n";

  if (win)
    return;

  win = gtk_window_new ();
  gtk_layer_init_for_window (GTK_WINDOW (win));
  gtk_layer_set_layer (GTK_WINDOW (win), GTK_LAYER_SHELL_LAYER_OVERLAY);
  gtk_window_set_decorated (GTK_WINDOW (win), FALSE);
  gtk_window_set_resizable (GTK_WINDOW (win), FALSE);
  gtk_window_set_title (GTK_WINDOW (win), "rotar");

  g_autoptr (GtkCssProvider) provider = gtk_css_provider_new ();
  gtk_css_provider_load_from_string (provider, css);   /* gtk ≥ 4.12 (antes load_from_data, deprecado) */
  gtk_style_context_add_provider_for_display (gtk_widget_get_display (win),
                                              GTK_STYLE_PROVIDER (provider),
                                              GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);

  btn = g_object_new (ROTAR_TYPE_BOTON_GIRADO, NULL);
  gtk_widget_add_css_class (btn, "rotar-botondo");
  gtk_widget_set_size_request (btn, ROTAR_BOTON, ROTAR_BOTON);
  gtk_widget_set_halign (btn, GTK_ALIGN_CENTER);
  gtk_widget_set_valign (btn, GTK_ALIGN_CENTER);
  gtk_button_set_icon_name (GTK_BUTTON (btn), "object-rotate-right-symbolic");
  g_signal_connect (btn, "clicked", G_CALLBACK (on_clicked), NULL);
  gtk_window_set_child (GTK_WINDOW (win), btn);
}

static void
hide_window (void)
{
  if (win)
    gtk_widget_set_visible (win, FALSE);
  if (vida_id)
  {
    g_source_remove (vida_id);
    vida_id = 0;
  }
}

static void
hide_window_con_motivo (const char *motivo)
{
  (void) motivo;   /* solo se usa en la traza (ROTAR_TRAZAS) */
  if (win && gtk_widget_get_visible (win))
    trace ("oculto botón (%s)", motivo);
  hide_window ();
}

static void
show_window (void)
{
  ensure_window ();
  anclar_esquina ();
  if (btn)
    gtk_button_set_icon_name (GTK_BUTTON (btn), icon_for (target_transform));
  gtk_window_present (GTK_WINDOW (win));
}

/* ── Arranque ──────────────────────────────────────────────────────────────────────────────────────────────────── */

static void
on_mbus_acquired (GObject *obj, GAsyncResult *res, gpointer user_data)
{
  (void) obj; (void) user_data;
  g_autoptr (GError) err = NULL;

  mbus = g_bus_get_finish (res, &err);
  if (!mbus)
  {
    g_warning ("rotar: no hay bus de sesión: %s", err ? err->message : "?");
    return;
  }
  trace ("bus de sesión OK; pidiendo GetCurrentState");
  refresh_state ();
}

static void
on_bus_acquired (GObject *obj, GAsyncResult *res, gpointer user_data)
{
  (void) obj; (void) user_data;
  g_autoptr (GError) err = NULL;

  bus = g_bus_get_finish (res, &err);
  if (!bus)
  {
    g_warning ("rotar: no hay bus del sistema: %s", err ? err->message : "?");
    return;
  }
  trace ("bus del sistema OK; reclamo y suscribo");
  subscribe_orientation ();
  g_bus_get (G_BUS_TYPE_SESSION, NULL, on_mbus_acquired, NULL);
}

int
main (int argc, char **argv)
{
  (void) argc; (void) argv;
  trace ("arrancando (pid %d, home %s)", getpid (), g_get_home_dir ());

  /* En la greeter (phrog, usuario greetd con HOME=/var/lib/greetd) NO hacemos nada: phrog de
   * este móvil crasheaba en bucle con el sensor reclamado (cores de 2026-12-10, con y sin
   * nuestro código). El servicio solo tiene sentido en la sesión phosh real. */
  {
    const char *home = g_get_home_dir ();
    if (home && g_str_has_prefix (home, "/var/lib/greetd"))
    {
      g_info ("rotar: sesión de greeter, no hago nada");
      return 0;
    }
  }

  /* systemd --user puede no exportar la dirección del bus de sesión */
  if (!g_getenv ("DBUS_SESSION_BUS_ADDRESS"))
  {
    char *addr = g_strdup_printf ("unix:path=/run/user/%d/bus", getuid ());
    g_setenv ("DBUS_SESSION_BUS_ADDRESS", addr, TRUE);
    g_free (addr);
  }
  /* y la del compositor (phoc lo crea en $XDG_RUNTIME_DIR/wayland-0 por defecto) */
  if (!g_getenv ("WAYLAND_DISPLAY"))
    g_setenv ("WAYLAND_DISPLAY", "wayland-0", FALSE);

  /* esperar al compositor: gtk_init() sin display disponible no tiene reintento */
  for (int i = 0; i < 60; i++)
  {
    const char *rt = g_get_user_runtime_dir ();
    const char *wd = g_getenv ("WAYLAND_DISPLAY");
    char *sock = g_strdup_printf ("%s/%s", rt ? rt : "/run/user/0", wd ? wd : "wayland-0");
    if (access (sock, F_OK) == 0)
    {
      g_free (sock);
      break;
    }
    g_free (sock);
    g_usleep (1000 * 1000);
  }

  gtk_init ();

  g_bus_get (G_BUS_TYPE_SYSTEM, NULL, on_bus_acquired, NULL);

  /* GTK4 ya no tiene gtk_main(): bucle GLib a secas */
  GMainLoop *loop = g_main_loop_new (NULL, FALSE);
  g_main_loop_run (loop);
  return 0;
}