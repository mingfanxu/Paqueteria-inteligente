#ifndef APP_HTTPD_H
#define APP_HTTPD_H

#include "esp_http_server.h"
#include "esp_camera.h"

esp_err_t startCameraServer(void);

esp_err_t index_handler(httpd_req_t *req);

esp_err_t flash_handler(httpd_req_t *req);

esp_err_t single_frame_handler(httpd_req_t *req);

#endif  // APP_HTTPD_H