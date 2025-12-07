#ifndef CONFIG_H
#define CONFIG_H

#define IR_SENSOR_PIN     GPIO_NUM_14  
#define BUZZER_PIN        GPIO_NUM_15  

#define IR_SENSOR_INVERT  1 
#define IR_SENSOR_ACTIVE_LOW 0         

//#define SERVER_IP         "192.168.1.82"  // 树莓派IP
//#define SERVER_IP         "192.168.137.118"
#define SERVER_IP         "192.168.1.80"
#define SERVER_PORT       9999            // 服务器端口
#define UPLOAD_ENDPOINT   "/api/upload"   // 上传接口

#define OBJECT_DETECT_THRESHOLD 30.0f     
#define STABLE_DELAY           2000       
#define UPLOAD_RETRY_COUNT       3        

#endif // CONFIG_H