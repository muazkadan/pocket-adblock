idf_component_register(SRCS "sensing.cpp"
                       INCLUDE_DIRS "include"
                       REQUIRES core net
                       PRIV_REQUIRES log esp_wifi esp_netif esp_timer lwip heap)
