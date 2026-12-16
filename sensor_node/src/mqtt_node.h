#ifndef MQTT_NODE_H
#define MQTT_NODE_H

// called once the node has an IP address - releases the MQTT thread
void mqtt_node_net_ready(void);

#endif
