#include "app_httpd.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "driver/ledc.h"
#include <string.h>
#include "esp_http_server.h"

#include <sys/socket.h>  
#include <netinet/in.h>  

static const char *TAG = "httpd";

static void set_cors_headers(httpd_req_t *req) {
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, OPTIONS");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Content-Type");
}
esp_err_t favicon_handler(httpd_req_t *req);

static const char index_html[] = R"rawliteral(
<!DOCTYPE html>
<html>
<head>
    <meta charset="UTF-8">
    <title>ESP32 OV2640 Simple Stream</title>
    <style>
        body { 
            text-align: center; 
            margin: 0;  
            padding: 0; 
            background: #f0f0f0; 
            overflow: hidden; 
        }
        #camera-img { 
            border: 3px solid #333; 
            border-radius: 8px; 
            width: 45vw;  
            height: 45vh; 
            max-width: 100%; 
            max-height: 95vh; 
            object-fit: cover; 
        }
        h1 { 
            color: #333; 
            font-family: Arial, sans-serif; 
            margin: 10px 0; 
        }
    </style>
</head>
<body>
    <h1>ESP32 Live camera</h1>
    <img id="camera-img" src="/stream" alt="MJPEG Stream" />
</body>
</html>
)rawliteral";

esp_err_t single_frame_handler(httpd_req_t *req) {
    camera_fb_t *fb = NULL;
    esp_err_t res = ESP_OK;
    uint8_t *_jpg_buf = NULL;
    size_t _jpg_buf_len = 0;

    for (int retry = 0; retry < 2; retry++) {
        fb = esp_camera_fb_get();
        if (fb) break; 
        ESP_LOGW(TAG, "Retry get camera frame (%d/2)", retry + 1);
        vTaskDelay(10 / portTICK_PERIOD_MS); 
    }
    if (!fb) {
        ESP_LOGE(TAG, "Failed to get camera frame (all retries failed)");
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Get frame failed");
        return ESP_FAIL;
    }

    // Formato JPEG 
    if (fb->format != PIXFORMAT_JPEG) {
        bool converted = frame2jpg(fb, 50, &_jpg_buf, &_jpg_buf_len);
        esp_camera_fb_return(fb);
        fb = NULL;
        vTaskDelay(100 / portTICK_PERIOD_MS);
        if (!converted) {
            ESP_LOGE(TAG, "JPEG conversion failed");
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Convert JPEG failed");
            return ESP_FAIL;
        }
    } else {
        _jpg_buf = fb->buf;
        _jpg_buf_len = fb->len;
    }

    // Enviar respuesta
    set_cors_headers(req);
    httpd_resp_set_type(req, "image/jpeg");
    char len_str[16];
    sprintf(len_str, "%u", (unsigned int)_jpg_buf_len);
    httpd_resp_set_hdr(req, "Content-Length", len_str);
    httpd_resp_set_hdr(req, "Connection", "close");
    res = httpd_resp_send(req, (const char*)_jpg_buf, _jpg_buf_len);

    if (res != ESP_OK) {
        ESP_LOGW(TAG, "Send frame failed: 0x%x", res);
    }

    // Liberar recursos rápidamente
    if (fb) esp_camera_fb_return(fb);
    if (_jpg_buf && !fb) heap_caps_free(_jpg_buf);

    return res;
}

esp_err_t mjpeg_stream_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "multipart/x-mixed-replace; boundary=frame");
    set_cors_headers(req);
    camera_fb_t *fb = NULL;
    esp_err_t res = ESP_OK;
    char *part_buf = NULL;
    size_t part_buf_len = 0;

    part_buf_len = strlen("\r\n--frame\r\nContent-Type: image/jpeg\r\nContent-Length: ") + 16 + 2;
    part_buf = (char *)malloc(part_buf_len);
    if (!part_buf) {
        ESP_LOGE(TAG, "Failed to allocate part buffer");
        return ESP_ERR_NO_MEM;
    }

    while (1) {
        fb = NULL;
        for (int retry = 0; retry < 2; retry++) {
            fb = esp_camera_fb_get();
            if (fb) break;
            ESP_LOGW(TAG, "Retry get camera frame for stream (%d/2)", retry + 1);
            vTaskDelay(10 / portTICK_PERIOD_MS);
        }
        if (!fb) {
            ESP_LOGW(TAG, "Failed to get camera frame, skip this frame");
            vTaskDelay(100 / portTICK_PERIOD_MS);
            continue;
        }

        int len = sprintf(part_buf, "\r\n--frame\r\nContent-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n", (unsigned int)fb->len);
        if (len < 0) {
            ESP_LOGE(TAG, "Failed to format part header");
            esp_camera_fb_return(fb);
            fb = NULL;
            vTaskDelay(100 / portTICK_PERIOD_MS);
            continue;
        }

        // Delimitador de marco de envío
        res = httpd_resp_send_chunk(req, part_buf, len);
        if (res != ESP_OK) {
            ESP_LOGE(TAG, "Failed to send part header: 0x%x", res);
            esp_camera_fb_return(fb);
            fb = NULL;
            break;  
        }

        // Enviar datos de imagen
        res = httpd_resp_send_chunk(req, (const char *)fb->buf, fb->len);
        if (res != ESP_OK) {
            ESP_LOGE(TAG, "Failed to send frame data: 0x%x", res);
            esp_camera_fb_return(fb);
            fb = NULL;
            break;  
        }

        // Liberar búfer de fotogramas
        esp_camera_fb_return(fb);
        fb = NULL;

        vTaskDelay(100 / portTICK_PERIOD_MS);
    }
    if (fb != NULL) {
        esp_camera_fb_return(fb);
    }

    free(part_buf);
    httpd_resp_send_chunk(req, NULL, 0);  // Indicar el final de la transmisión
    return res;
}

esp_err_t index_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "text/html");
    set_cors_headers(req);  // Permitir CORS
    return httpd_resp_send(req, index_html, HTTPD_RESP_USE_STRLEN);
}

esp_err_t flash_handler(httpd_req_t *req) {
    char buf[100];
    ssize_t len = httpd_req_recv(req, buf, sizeof(buf)-1);
    if (len <= 0) {
        return len < 0 ? len : ESP_FAIL;
    }
    buf[len] = '\0';

    // Analizar el valor de brillo
    int duty = atoi(buf);
    if (duty < 0 || duty > 255) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid brightness");
    }

    // Controlar el flash (usando el controlador LEDC)
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, duty);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);

    return httpd_resp_sendstr(req, "Flash updated");
}

static httpd_handle_t start_webserver(void) {
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 8080;
    config.recv_wait_timeout = 3;  // Tiempo de espera recibido en 3 segundos
    config.send_wait_timeout = 3;  // Tiempo de espera de envío en 3 segundos
    config.max_open_sockets = 5;  // Número de conexiones

    httpd_handle_t server = NULL;
    if (httpd_start(&server, &config) == ESP_OK) {
        // Enrutamiento de ruta raíz（/）
        httpd_uri_t index_uri = {.uri = "/", .method = HTTP_GET, .handler = index_handler};
        httpd_register_uri_handler(server, &index_uri);
        // Enrutamiento de imágenes de un solo fotograma（/single_frame）
        httpd_uri_t single_frame_uri = {.uri = "/single_frame", .method = HTTP_GET, .handler = single_frame_handler};
        httpd_register_uri_handler(server, &single_frame_uri);

        // Enrutamiento de flujo de video MJPEG（/stream）
        httpd_uri_t mjpeg_stream_uri = {.uri = "/stream", .method = HTTP_GET, .handler = mjpeg_stream_handler};
        httpd_register_uri_handler(server, &mjpeg_stream_uri);

        // Enrutamiento flash（/flash）
        httpd_uri_t flash_uri = {.uri = "/flash", .method = HTTP_POST, .handler = flash_handler};
        httpd_register_uri_handler(server, &flash_uri);

        // Registra la ruta favicon.ico para manejar las solicitudes predeterminadas del navegador.
        httpd_uri_t favicon_uri = {.uri = "/favicon.ico", .method = HTTP_GET, .handler = favicon_handler};
        httpd_register_uri_handler(server, &favicon_uri);

        ESP_LOGI(TAG, "Web server started with simple stream");
    }
    return server;
}

// Iniciar el servidor HTTP de la cámara
esp_err_t startCameraServer(void) {
    httpd_handle_t server = start_webserver();
    return server ? ESP_OK : ESP_FAIL;
}

esp_err_t favicon_handler(httpd_req_t *req) {
    // Devuelve 204 Sin contenido, no se transmitirán datos.
    httpd_resp_set_status(req, "204 No Content");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

