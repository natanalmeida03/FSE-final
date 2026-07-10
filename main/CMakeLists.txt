idf_component_register(
    SRCS "main.c" "lcd1602.c"
    INCLUDE_DIRS "."
    EMBED_TXTFILES "index.html"
    PRIV_REQUIRES esp_wifi esp_http_server esp_http_client esp-tls
                  nvs_flash json driver mbedtls esp_netif
)
