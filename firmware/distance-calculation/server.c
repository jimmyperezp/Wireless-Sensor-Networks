/*
 * server.c  -  BALIZA FIJA (ancla) del sistema de localizacion del parking
 *
 * Es la raiz de la red RPL. Cada coche (client.c) le envia balizas UDP
 * periodicas. Para CADA coche por separado, el servidor:
 *   1. lee el RSSI de cada baliza,
 *   2. acumula WINDOW_SIZE balizas (una "ventana") y calcula su RSSI medio,
 *   3. convierte ese RSSI medio en distancia con el modelo log-distancia:
 *
 *          d = D_REF * 10^((RSSI_REF - RSSI_medio) / (10 * n))
 *
 *   4. imprime el resultado y guarda la ultima distancia de cada coche
 *      (la usara la fase de localizacion).
 *
 * Si un coche deja de enviar durante CLIENT_TIMEOUT_S segundos, se da por
 * perdido y su hueco en la tabla queda libre para otro coche.
 *
 * Salida por el puerto serie:
 *   NUEVO,<id>                       -> llega la primera baliza de un coche
 *   DIST,<id>,<rssi_medio>,<dist_m>  -> nueva distancia de un coche
 *   PERDIDO,<id>                     -> el coche lleva CLIENT_TIMEOUT_S sin enviar
 *   LLENO,<id>                       -> tabla llena: ese coche no se puede seguir
 *
 * <id> es el Node ID del coche: los 2 ultimos bytes de su direccion (el mismo
 * numero que imprime el coche al arrancar).
 *
 * NOTA: el servidor NO responde a los coches. Si en el futuro el coche
 * necesita conocer su distancia o su posicion, habra que anadir un mensaje
 * de respuesta servidor -> cliente.
 */

#include "contiki.h"
#include "net/ipv6/simple-udp.h"
#include "net/ipv6/uip.h"
#include "net/packetbuf.h"
#include "net/netstack.h"
#include "net/routing/routing.h"
#include <stdio.h>
#include <string.h>
#include <math.h>


/* ========================= CONSTANTES COMUNES ========================= */
/* (deben ser IGUALES en client.c y server.c)                             */
#define UDP_PORT_SERVER   5678
#define UDP_PORT_CLIENT   8765
#define MSG_BEACON        1

/* Mensaje que el cliente envia al servidor (baliza): tipo "beacon_msg_t".
   Contiene 1 campo (1 byte):
     - type: tipo de mensaje. Siempre vale MSG_BEACON.
   El contenido apenas importa: lo que mide el servidor es la potencia (RSSI)
   con la que llega. "packed" impide que el compilador anada bytes de relleno.
*/
typedef struct __attribute__((packed)) {
  uint8_t type;             /* MSG_BEACON */
} beacon_msg_t;
/* ====================================================================== */


/* ========================= CONFIGURACION ========================= */
#define RSSI_REF_DBM      (-52.1f)  /* RSSI a la distancia de referencia */
#define D_REF_CM          100       /* distancia de referencia: 1 m */
#define PATH_LOSS_N       1.91f     /* exponente de perdidas n */

#define WINDOW_SIZE       50

#define MAX_CLIENTS       8         /* coches que se pueden seguir a la vez */
#define CLIENT_TIMEOUT_S  15        /* s sin paquetes -> el coche se da por perdido */
/* ================================================================= */


/* Socket UDP: guarda los puertos y la funcion de recepcion */
static struct simple_udp_connection udp_conn;

/* Ficha de cada coche. Cada uno tiene sus propios acumuladores, para que
   las muestras de coches distintos no se mezclen en la misma ventana. */
typedef struct {
  uint8_t       in_use;          /* 1 = hueco ocupado por un coche */
  uip_ipaddr_t  addr;            /* direccion IPv6 del coche */
  uint16_t      node_id;         /* 2 ultimos bytes de la direccion */
  int32_t       sum_rssi;        /* suma de los RSSI de la ventana */
  uint16_t      n_samples;       /* balizas recibidas en la ventana */
  clock_time_t  last_seen;       /* instante de la ultima baliza */
  uint32_t      last_dist_cm;    /* ultima distancia calculada (0 = aun ninguna) */
} client_t;

static client_t clients[MAX_CLIENTS];

/* Ultimo coche rechazado por tabla llena (para imprimir LLENO una sola vez) */
static uint16_t last_full_id;
static uint8_t  full_reported = 0;

PROCESS(rssi_server_process, "RSSI server");
AUTOSTART_PROCESSES(&rssi_server_process);

/*---------------------------------------------------------------------------*/
/* d = D_REF * 10^((RSSI_REF - rssi) / (10 n)) */
static uint32_t
rssi_to_distance_cm(float rssi_mean)
{
  float expo = (RSSI_REF_DBM - rssi_mean) / (10.0f * PATH_LOSS_N);
  return (uint32_t)((float)D_REF_CM * powf(10.0f, expo) + 0.5f);
}

/* Imprime un valor *100 como numero con 2 decimales (printf sin %f) */
static void
print_x100(int32_t v)
{
  if(v < 0) {
    printf("-");
    v = -v;
  }
  printf("%ld.%02ld", (long)(v / 100), (long)(v % 100));
}

/* Redondea x*100 a entero (sirve para positivos y negativos) */
static int32_t
round_x100(float x)
{
  return (int32_t)(x * 100.0f + (x < 0 ? -0.5f : 0.5f));
}
/*---------------------------------------------------------------------------*/
/* Busca el coche en la tabla. Si es nuevo, le asigna un hueco libre.
   Devuelve NULL si la tabla esta llena. */
static client_t *
find_or_add_client(const uip_ipaddr_t *addr)
{
  int i;
  client_t *free_slot = NULL;
  uint16_t id = ((uint16_t)addr->u8[14] << 8) | addr->u8[15];

  for(i = 0; i < MAX_CLIENTS; i++) {
    if(clients[i].in_use) {
      if(uip_ipaddr_cmp(&clients[i].addr, addr)) {
        return &clients[i];             /* coche ya conocido */
      }
    } else if(free_slot == NULL) {
      free_slot = &clients[i];          /* primer hueco libre */
    }
  }

  if(free_slot == NULL) {
    /* Tabla llena: se avisa una sola vez por coche rechazado */
    if(!full_reported || last_full_id != id) {
      printf("LLENO,%u\n", id);
      last_full_id = id;
      full_reported = 1;
    }
    return NULL;
  }

  /* Coche nuevo: se inicializa su ficha */
  memset(free_slot, 0, sizeof(*free_slot));
  free_slot->in_use = 1;
  uip_ipaddr_copy(&free_slot->addr, addr);
  free_slot->node_id = id;

  printf("NUEVO,%u\n", id);
  return free_slot;
}
/*---------------------------------------------------------------------------*/
/* Se llama cuando la ventana de un coche tiene WINDOW_SIZE balizas:
   calcula el RSSI medio y la distancia, los imprime y reinicia la ventana. */
static void
close_window(client_t *c)
{
  float mean = (float)c->sum_rssi / (float)c->n_samples;

  c->last_dist_cm = rssi_to_distance_cm(mean);

  printf("NEW MEASURE--> ID: %u,", c->node_id);
  printf(" RSSI: ");
  print_x100(round_x100(mean));
  printf(", DISTANCE: ");
  print_x100((int32_t)c->last_dist_cm);
  printf("\n");

  c->sum_rssi = 0;
  c->n_samples = 0;
}

/* Libera los coches que llevan CLIENT_TIMEOUT_S sin enviar nada */
static void
check_timeouts(void)
{
  int i;
  for(i = 0; i < MAX_CLIENTS; i++) {
    if(clients[i].in_use &&
       (clock_time() - clients[i].last_seen) > (clock_time_t)CLIENT_TIMEOUT_S * CLOCK_SECOND) {
      printf("PERDIDO,%u\n", clients[i].node_id);
      clients[i].in_use = 0;
      full_reported = 0;              /* hay hueco: se podra volver a avisar */
    }
  }
}
/*---------------------------------------------------------------------------*/
/* Se ejecuta cada vez que llega una baliza de un coche */
static void
udp_rx_callback(struct simple_udp_connection *conn,
                const uip_ipaddr_t *sender_addr,
                uint16_t sender_port,
                const uip_ipaddr_t *receiver_addr,
                uint16_t receiver_port,
                const uint8_t *data,
                uint16_t datalen)
{

  beacon_msg_t msg;
  int16_t rssi;
  client_t *c;

  if(datalen < sizeof(msg)) {
    return;
  }
  memcpy(&msg, data, sizeof(msg));   /* memcpy: el buffer puede no estar alineado */
  if(msg.type != MSG_BEACON) {
    return;
  }

  /* RSSI de esta baliza: leer cuanto antes (el packetbuf se sobrescribe) */
  rssi = (int16_t)packetbuf_attr(PACKETBUF_ATTR_RSSI);

  c = find_or_add_client(sender_addr);
  if(c == NULL) {
    return;             /* tabla llena: se ignora este coche */
  }
  c->last_seen = clock_time();

  c->sum_rssi += rssi;
  c->n_samples++;

  if(c->n_samples >= WINDOW_SIZE) {
    close_window(c);
  }
}
/*---------------------------------------------------------------------------*/
PROCESS_THREAD(rssi_server_process, ev, data)
{
  static struct etimer timeout_timer;

  PROCESS_BEGIN();

  /* El servidor es la raiz RPL: forma la red y los coches obtienen su IP */
  NETSTACK_ROUTING.root_start();

  /* Puerto local 5678, acepta cualquier remitente (NULL), puerto remoto 8765.
     udp_rx_callback se ejecuta con cada baliza recibida. */
  simple_udp_register(&udp_conn, UDP_PORT_SERVER, NULL,
                      UDP_PORT_CLIENT, udp_rx_callback);

  /* Los float se imprimen con print_x100 (el printf no soporta %f) */
  printf("RSSI server listo. RSSI_ref=");
  print_x100(round_x100(RSSI_REF_DBM));
  printf(" dBm @ %u cm, n=", D_REF_CM);
  print_x100(round_x100(PATH_LOSS_N));
  printf(", ventana=%u, max_coches=%u\n", WINDOW_SIZE, MAX_CLIENTS);

  /* Cada segundo se revisa si algun coche ha dejado de enviar */
  etimer_set(&timeout_timer, CLOCK_SECOND);
  while(1) {
    PROCESS_WAIT_EVENT_UNTIL(etimer_expired(&timeout_timer));
    etimer_reset(&timeout_timer);
    check_timeouts();
  }

  PROCESS_END();
}

