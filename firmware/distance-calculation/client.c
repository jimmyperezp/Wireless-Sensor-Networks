/*
 * client.c  -  NODO DEL COCHE del sistema de localizacion del parking
 *
 * Espera a unirse a la red RPL, obtiene la IP del servidor (la baliza fija,
 * raiz RPL) y le envia balizas UDP periodicas. El servidor mide el RSSI de
 * cada baliza y calcula la distancia a este coche.
 *
 * NOTA: el servidor NO responde al cliente. La distancia se calcula y se
 * muestra solo en el servidor. Si en el futuro el coche necesita conocer su
 * distancia o su posicion, habra que anadir un mensaje servidor -> cliente.
 */

#include "contiki.h"
#include "net/ipv6/simple-udp.h"
#include "net/ipv6/uip.h"
#include "net/netstack.h"
#include "net/routing/routing.h"
#include "net/linkaddr.h"
#include "leds.h"
#include <stdio.h>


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
//Periodo entre balizas */
#define SEND_INTERVAL   (CLOCK_SECOND / 10)
/* ================================================================= */

/* Socket UDP: guarda los puertos y se configura con simple_udp_register */
static struct simple_udp_connection udp_conn;

PROCESS(rssi_client_process, "RSSI client");
AUTOSTART_PROCESSES(&rssi_client_process);

/*---------------------------------------------------------------------------*/
PROCESS_THREAD(rssi_client_process, ev, data)
{

  static struct etimer periodic;      /* marca el ritmo de envio (SEND_INTERVAL) */
  static uip_ipaddr_t server_addr;    /* IP del servidor (raiz RPL) */
  static uint16_t node_id;            /* 2 ultimos bytes de la direccion de este nodo */
  beacon_msg_t msg;                   /* se rellena y se envia sin esperas entre medias */

  PROCESS_BEGIN();

  /* Puerto local 8765, acepta cualquier remitente (NULL), puerto remoto 5678.
     Callback NULL: el cliente no recibe mensajes del servidor. */
  simple_udp_register(&udp_conn, UDP_PORT_CLIENT, NULL, UDP_PORT_SERVER, NULL);

  /* Mismo numero que usa el servidor como <id> en sus lineas */
  node_id = ((uint16_t)linkaddr_node_addr.u8[LINKADDR_SIZE - 2] << 8) |
            linkaddr_node_addr.u8[LINKADDR_SIZE - 1];
  printf("RSSI client listo. Node ID: %u\n", node_id);

  etimer_set(&periodic, SEND_INTERVAL);
  while(1) {
    /* El proceso duerme hasta que vence el temporizador (sin bloquear la red) */
    PROCESS_WAIT_EVENT_UNTIL(etimer_expired(&periodic));
    etimer_reset(&periodic);

    /* Solo se envia si hay red y se conoce la raiz (el servidor) */
    if(NETSTACK_ROUTING.node_is_reachable() &&
       NETSTACK_ROUTING.get_root_ipaddr(&server_addr)) {
      msg.type = MSG_BEACON;
      simple_udp_sendto(&udp_conn, &msg, sizeof(msg), &server_addr);
      leds_off(LEDS_RED);
      leds_toggle(LEDS_GREEN);
      //Red ya disponible. Se apaga el rojo y el verde parpadea con cada envío

    }
    else leds_on(LEDS_RED); //Si la red no está lista, el led rojo lo indica.
  }

  PROCESS_END();
}

