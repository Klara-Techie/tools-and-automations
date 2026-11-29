#pragma once
#define OTA_PASSWORD NODE_PASSWORD

#define HOME_SSID "Black Pearl"
#define HOME_PASSWORD "Karthik_Ravi"
#define AP_SSID "Home-Automation"
#define AP_PASSWORD "black-pearl-2306"
#define ADMIN_USER "admin"
#define ADMIN_PASSWORD "black-pearl-2306"
#define NODE_PASSWORD "black-pearl-2306"

// Confirm that this address is unused and outside the router's DHCP pool.
#define MASTER_IP IPAddress(192, 168, 0, 200)
#define RECEIVER_IP IPAddress(192, 168, 0, 201)
#define ROUTER_GATEWAY IPAddress(192, 168, 0, 1)
#define ROUTER_SUBNET IPAddress(255, 255, 255, 0)

// Entertainment relay GPIOs are now on this master ESP32.
#define LIVING_TV 25
#define LIVING_AMP 26
#define LIVING_LED 27
#define LIVING_ACTIVE_LOW true
#define AP_IP IPAddress(192, 168, 4, 1)
