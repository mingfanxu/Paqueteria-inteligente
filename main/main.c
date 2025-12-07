#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_camera.h"
#include "esp_http_client.h"
#include "esp_wifi.h"
#include "driver/gpio.h"
#include "sdkconfig.h"

#include "esp_timer.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_wifi_types.h"
#include "esp_flash.h"
#include "esp_netif.h"

#include <rom/ets_sys.h> 
#include <soc/soc.h>         
#include <soc/rtc_cntl_reg.h>
#include <esp_sleep.h> 

#include "config.h"
#include "camera_config.h"
#include "wifi_config.h"
#include "app_httpd.h"

static const char *TAG = "Paqueteria inteligente";
bool is_wifi_connected = false;  
static bool sensor_calibrated = false;
static int empty_box_state = -1;  
static bool is_object_present = false;  

static bool last_object_present = false;


// Control del zumbador
void buzzer_beep(int duration_ms) {
    gpio_set_level(BUZZER_PIN, 0);
    vTaskDelay(duration_ms / portTICK_PERIOD_MS);
    gpio_set_level(BUZZER_PIN, 1);
}

// Subir imágenes al servidor
esp_err_t upload_image(const char *event_type, camera_fb_t *fb) {
    if (!fb) {
        ESP_LOGE(TAG, "La adquisición de la imagen falló");
        return ESP_FAIL;
    }
    
    char url[128];
    sprintf(url, "http://%s:%d%s", SERVER_IP, SERVER_PORT, UPLOAD_ENDPOINT);
    
    esp_http_client_config_t config = {
        .url = url,
        .method = HTTP_METHOD_POST,
    };
    
    esp_http_client_handle_t client = esp_http_client_init(&config);
    
    // Establecer encabezados de solicitud POST
    esp_http_client_set_header(client, "Content-Type", "multipart/form-data; boundary=boundary");
    
    // Construir datos POST
    char *post_data = (char *)malloc(fb->len + 512);
    if (!post_data) {
        ESP_LOGE(TAG, "Error en la asignación de memoria");
        esp_camera_fb_return(fb);
        esp_http_client_cleanup(client);
        return ESP_FAIL;
    }
    
    // Creación de datos de formularios multiparte
    int len = sprintf(post_data, 
        "--boundary\r\n"
        "Content-Disposition: form-data; name=\"event_type\"\r\n\r\n"
        "%s\r\n"
        "--boundary\r\n"
        "Content-Disposition: form-data; name=\"image\"; filename=\"image.jpg\"\r\n"
        "Content-Type: image/jpeg\r\n\r\n", event_type);
    
    memcpy(post_data + len, fb->buf, fb->len);
    len += fb->len;
    len += sprintf(post_data + len, "\r\n--boundary--\r\n");
    
    // Enviar solicitud
    esp_http_client_set_post_field(client, post_data, len);
    esp_err_t err = esp_http_client_perform(client);
    
    // Comprobar respuesta
    if (err == ESP_OK) {
        int status_code = esp_http_client_get_status_code(client);
        if (status_code == 200) {
            ESP_LOGI(TAG, "Imagen cargada exitosamente");
        } else {
            ESP_LOGE(TAG, "Error en la carga, código de estado: %d", status_code);
            err = ESP_FAIL;
        }
    } else {
        ESP_LOGE(TAG, "La solicitud HTTP falló.: %s", esp_err_to_name(err));
    }
    
    // Limpiar recursos
    free(post_data);
    esp_camera_fb_return(fb);
    esp_http_client_cleanup(client);
    return err;
}

// Toma una foto y súbela
void capture_and_upload(const char *event_type) {
    camera_fb_t *fb = NULL;
    for (int i = 0; i < 3; i++) {
        fb = esp_camera_fb_get();
        if (fb) break;
        ESP_LOGW(TAG, "Intente nuevamente adquirir fotogramas de la cámara(%d/3)", i+1);
        vTaskDelay(200 / portTICK_PERIOD_MS);
    }
    if (!fb) {
        ESP_LOGE(TAG, "[%s] Foto fallida", event_type);
        //buzzer_beep(1000); 
        return;
    }

    ESP_LOGI(TAG, "[%s] Foto tomada con éxito,tamaño:%zu bytes", event_type, fb->len);
    for (int i = 0; i < UPLOAD_RETRY_COUNT; i++) {
        if (upload_image(event_type, fb) == ESP_OK) {
            if (strcmp(event_type, "deposit") == 0) {
                buzzer_beep(200); // Un pitido corto
            } else if (strcmp(event_type, "takeout") == 0) {
                buzzer_beep(200);
                vTaskDelay(100 / portTICK_PERIOD_MS);
                //buzzer_beep(200); 
            }
            esp_camera_fb_return(fb);
            return;
        }
        ESP_LOGW(TAG, "Reintentar carga(%d/3)", i+1);
        vTaskDelay(1000 / portTICK_PERIOD_MS);
    }

    ESP_LOGE(TAG, "[%s] Error en la carga", event_type);
    //buzzer_beep(1000); 
    esp_camera_fb_return(fb);
}

void sensor_calibrate_task(void *pvParameters) {
    while (!is_wifi_connected) {
        ESP_LOGI(TAG, "Tarea de calibración: Esperando conexión WiFi...");
        vTaskDelay(1000 / portTICK_PERIOD_MS);
    }
    
    int retry = 3; // Maximo 3 veces
    while (retry-- > 0) {
        ESP_LOGI(TAG, "Confirmación de inicio sin obstáculos%d/3...", 4 - retry);
        int init_samples[5];
        int init_count0 = 0;
        for (int i = 0; i < 5; i++) {
            init_samples[i] = gpio_get_level(IR_SENSOR_PIN);
            if (init_samples[i] == 0) init_count0++;
            vTaskDelay(300 / portTICK_PERIOD_MS);
        }
        
        if (init_count0 >= 3) {
            // Exitoso, salga y vuelva a intentarlo.
            sensor_calibrated = true;
            last_object_present = false;
            is_object_present = false;
            
            ESP_LOGI(TAG, "===== Calibración exitosa!=====");
            ESP_LOGI(TAG, "Mode de sensor:Nivel alto");
            ESP_LOGI(TAG, "Estado inicial:Ningún objeto");
            ESP_LOGI(TAG, "Nivel=1(Oscurecido)→ Hay un objeto (Depósito)");
            ESP_LOGI(TAG, "Nivel=0(Sin obstrucciones)→ Sin objeto(Depósito)");
            
            vTaskDelete(NULL);
            return;
        } else {
            ESP_LOGW(TAG, "Error al confirmar la vista sin obstrucciones! Valor de muestra actual:%d,%d,%d,%d,%d,Rever%dveces",
                     init_samples[0], init_samples[1], init_samples[2], init_samples[3], init_samples[4], retry);
            vTaskDelay(1000 / portTICK_PERIOD_MS); 
        }
    }
    
    ESP_LOGE(TAG, "Error");
    vTaskDelete(NULL);
}

void sensor_task(void *pvParameters) {
    while (1) {
        if (!sensor_calibrated) {
            ESP_LOGI(TAG, "Sin calibrar, pruebas no realizadas en este momento.");
            vTaskDelay(1000 / portTICK_PERIOD_MS);
            continue;
        }
        //Detectar una vez cada 5 segundos
        vTaskDelay(5000 / portTICK_PERIOD_MS);
        
        // Muestreo múltiple para obtener valores estables
        int sample_values[5];
        int count0 = 0, count1 = 0;
        vTaskDelay(500 / portTICK_PERIOD_MS);

        for (int i = 0; i < 5; i++) {
            sample_values[i] = gpio_get_level(IR_SENSOR_PIN);
            if (sample_values[i] == 0) count0++;
            else count1++;
            vTaskDelay(200 / portTICK_PERIOD_MS);
        }
        
        // Determinar el valor estable y la estabilidad.
        int stable_val = (count0 >= 3) ? 0 : 1;
        bool is_stable = (count0 >= 3 || count1 >= 3);
        
        if (!is_stable) {
            ESP_LOGI(TAG, "===== Ciclo de pruebas=====");
            ESP_LOGI(TAG, "Fluctuaciones del estado del sensor, valores muestreados:%d,%d,%d,%d,%d → Omitir esta prueba",
                     sample_values[0], sample_values[1], sample_values[2], sample_values[3], sample_values[4]);
            ESP_LOGI(TAG, "--------------------------");
            continue;
        }
        
        bool current_has_object;
        //inactivos cuando no hay un objeto, activo cuando hay un objeto"
        if (IR_SENSOR_ACTIVE_LOW == 1) {
            current_has_object = (stable_val == 0);
        } else {
            current_has_object = (stable_val == 1);
        }
        
        ESP_LOGI(TAG, "===== Ciclo de pruebas=====");
        ESP_LOGI(TAG, "5 valores de muestra:%d,%d,%d,%d,%d → 0Aparecer%dveces,1Aparecer%dveces",
                sample_values[0], sample_values[1], sample_values[2], sample_values[3], sample_values[4],
                count0, count1);
        ESP_LOGI(TAG, "Nivel bruto del sensor:%d | Valor estable:%d(%s)",
                 sample_values[4], stable_val, is_stable ? "Estabilizar" : "Inestable");
        ESP_LOGI(TAG, "Valor de caja vacía:%d | Configuración inversa:%d | Hay un objeto:%s",
                 empty_box_state, IR_SENSOR_INVERT,
                 current_has_object ? "YES" : "NO");
        ESP_LOGI(TAG, "Estado anterior:%s", last_object_present ? "YES" : "NO");
        
        if (current_has_object != last_object_present) {
            ESP_LOGI(TAG, "Cambio de estado! Estabilización confirmada...");
            vTaskDelay(STABLE_DELAY / portTICK_PERIOD_MS); 
            
            int confirm_values[5];
            int confirm_count0 = 0, confirm_count1 = 0;
            for (int i = 0; i < 5; i++) {
                confirm_values[i] = gpio_get_level(IR_SENSOR_PIN);
                if (confirm_values[i] == 0) confirm_count0++;
                else confirm_count1++;
                vTaskDelay(100 / portTICK_PERIOD_MS);
            }
            int confirm_val = (confirm_count0 >= 3) ? 0 : 1;
            bool confirm_stable = (confirm_count0 >= 3 || confirm_count1 >= 3);
            
            if (!confirm_stable) {
                ESP_LOGI(TAG, "Confirmación secundaria de fluctuaciones de estado, no tomar fotografías.");
                ESP_LOGI(TAG, "--------------------------");
                continue;
            }
            
            bool confirm_has_object;
            if (IR_SENSOR_ACTIVE_LOW == 1) {
                confirm_has_object = (confirm_val == 0);
            } else {
                confirm_has_object = (confirm_val == 1);
            }
            
            if (confirm_has_object == current_has_object) {
                if (confirm_has_object) {
                    // 无→有：存入事件（拍1张）
                    ESP_LOGI(TAG, "===== Confirmación final: ¡Objeto guardado! Activar captura de foto. =====");
                    capture_and_upload("deposit");
                } else {
                    // 有→无：取出事件（拍1张）
                    ESP_LOGI(TAG, "===== Confirmación final: ¡Objeto eliminado! Activar captura de foto. =====");
                    capture_and_upload("takeout");
                    vTaskDelay(1000 / portTICK_PERIOD_MS);
                }
                last_object_present = confirm_has_object;
                is_object_present = confirm_has_object;
                ESP_LOGI(TAG, "Actualización de estado: actualmente hay un objeto. = %s", confirm_has_object ? "YES" : "NO");
            } else {
                ESP_LOGI(TAG, "Estado fluctuante, cambios no confirmados, no se tomaron fotos.");
            }
        } else {
            ESP_LOGI(TAG, "Sin cambios de condición, no se tomaron fotografías.");
        }
        ESP_LOGI(TAG, "--------------------------");
    }
}

void gpio_init() {
    // Sensor infrarrojo
    gpio_reset_pin(IR_SENSOR_PIN);
    gpio_set_direction(IR_SENSOR_PIN, GPIO_MODE_INPUT);
    
    gpio_set_pull_mode(IR_SENSOR_PIN, GPIO_PULLUP_ONLY); 
    
    // zumbador
    gpio_reset_pin(BUZZER_PIN);
    gpio_set_direction(BUZZER_PIN, GPIO_MODE_OUTPUT);
    gpio_set_level(BUZZER_PIN, 1);  

    gpio_reset_pin(GPIO_NUM_26);  // SDA
    gpio_reset_pin(GPIO_NUM_27);  // SCL
    gpio_set_direction(GPIO_NUM_26, GPIO_MODE_INPUT_OUTPUT);  
    gpio_set_direction(GPIO_NUM_27, GPIO_MODE_INPUT_OUTPUT); 
    gpio_set_pull_mode(GPIO_NUM_26, GPIO_PULLUP_ONLY);  
    gpio_set_pull_mode(GPIO_NUM_27, GPIO_PULLUP_ONLY);  
}

bool wait_wifi_connected(void) {
    int timeout = 15;  
    ESP_LOGI(TAG, "Esperando conexión WiFi...");
    while (timeout-- > 0) {
        if (is_wifi_connected) {
            ESP_LOGI(TAG, "El wifi está conectado. Iniciando la inicialización de la cámara.");
            return true;
        }
        vTaskDelay(1000 / portTICK_PERIOD_MS);
        ESP_LOGI(TAG, "Esperando conexión WiFi(Falta%d seg)", timeout);
    }
    ESP_LOGE(TAG, "Se agotó el tiempo de conexión WiFi,No se puede inicializar la cámara");
    return false;
}

void wifi_start_task(void *pvParameters) {
    wifi_init_sta();  
    vTaskDelete(NULL);  
}

void app_main() {
    esp_reset_reason_t reset_reason = esp_reset_reason();
    ESP_LOGI(TAG, "Motivo de reinicio: %d", reset_reason);
    
    if (reset_reason == ESP_RST_BROWNOUT) {
        ESP_LOGE(TAG, "Se detectó una fuente de alimentación insuficiente, lo que provocó un reinicio. Conecte una fuente de alimentación externa de 5 V y 2 A.");
    }
    
    // Inicializar NVS
    ESP_LOGI(TAG, "Borrar datos históricos...");
    ESP_ERROR_CHECK(nvs_flash_erase()); // Borrar NVS en cada arranque
    // Reinicializar NVS
    esp_err_t ret = nvs_flash_init();
    ESP_ERROR_CHECK(ret);
    ESP_LOGI(TAG, "NVSInicialización completada");

    is_object_present = false;
    last_object_present = false;
    sensor_calibrated = false;
    empty_box_state = -1;
    
    // Inicializar WiFi
    ESP_LOGI(TAG, "Inicializar WiFi...");
    //wifi_init_sta();
    xTaskCreate(wifi_start_task, "wifi_start_task", 4096, NULL, 3, NULL); 
    esp_wifi_set_ps(WIFI_PS_MIN_MODEM); 

    // Inicializar GPIO
    gpio_init();

    if (!wait_wifi_connected()) {
        ESP_LOGE(TAG, "Falló la conexión WiFi, falló el inicio del sistema.");
        return;
    }
    
    // Inicializar la cámara
    ESP_LOGI(TAG, "Inicializar la cámara...");
    esp_err_t err = esp_camera_init(&camera_config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "La inicialización de la cámara falló: %s", esp_err_to_name(err));
        return;
    }
    ESP_LOGI(TAG, "Inicialización de la cámara exitosa!");

    // Iniciar el servidor HTTP
    esp_err_t httpd_err = startCameraServer();
    if (httpd_err == ESP_OK) {
        ESP_LOGI(TAG, "El servidor HTTP se inició exitosamente! ");
    } else {
        ESP_LOGE(TAG, "El servidor HTTP no pudo iniciarse.: %s", esp_err_to_name(httpd_err));
    }
    
    is_object_present = false;
    last_object_present = false;
    sensor_calibrated = false;
    empty_box_state = -1;

    ESP_LOGI(TAG, "Se completó la inicialización de la variable de estado del núcleo：");
    ESP_LOGI(TAG, "Hay un objeto=%s | Estado anterior=%s | Calibrado=%s | Valor de caja vacía=%d",
            is_object_present ? "YES" : "NO",
            last_object_present ? "YES" : "NO",
            sensor_calibrated ? "YES" : "NO",
            empty_box_state);

    xTaskCreate(sensor_calibrate_task, "sensor_calibrate_task", 4096, NULL, 4, NULL);
    
    xTaskCreate(sensor_task, "sensor_task", 4096, NULL, 3, NULL);
    
    ESP_LOGI(TAG, "Inicialización del sistema completada!");
}