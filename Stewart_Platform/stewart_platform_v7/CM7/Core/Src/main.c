/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * @file           : main.c
  * @brief          : Main program body
  ******************************************************************************
  * @attention
  *
  * Copyright (c) 2026 STMicroelectronics.
  * All rights reserved.
  *
  * This software is licensed under terms that can be found in the LICENSE file
  * in the root directory of this software component.
  * If no LICENSE file comes with this 1software, it is provided AS-IS.
  *
  ******************************************************************************
  */
/* USER CODE END Header */
/* Includes ------------------------------------------------------------------*/
#include "main.h"

/* Private includes ----------------------------------------------------------*/
/* USER CODE BEGIN Includes */
#include <stdio.h>
#include <string.h>
#include <stdbool.h>

/* USER CODE END Includes */

/* Private typedef -----------------------------------------------------------*/
/* USER CODE BEGIN PTD */
// --- Stewart platform state ---
typedef enum{
	SLEEP_STANDBY,
	FORWARD,
	BRAKE,
	BACKWARD,
	HOMING                 // open-loop retract to end stops (used to recover from a fault)
} stewart_state;

// --- command direction ---
typedef enum{
	GO,
	REVERSE,
	STOP,
	CLEAR
} command_direction;


// --- one actuator: H-bridge + encoder ---
typedef struct{
	// PWM (speed)
	TIM_HandleTypeDef *timer;
	uint32_t channel;
	// direction pins
	GPIO_TypeDef *gpioportA;
	uint16_t GPIOPinA;
	GPIO_TypeDef *gpioportB;
	uint16_t GPIOPinB;
	// encoder: a TIM in encoder mode
	TIM_HandleTypeDef *enc_timer;
	uint8_t enc_invert;          // set to 1 if this leg counts NEGATIVE while extending
	uint16_t enc_last;           // last raw 16-bit counter value
	int32_t position_ticks;      // signed position (+ extending)
	int32_t speed_ticks;         // ticks since last speed update (signed)
} motor;

// Result output format for findmin
typedef struct{
	uint32_t idx;
	uint32_t value;
} minResult;

/* USER CODE END PTD */

/* Private define ------------------------------------------------------------*/
/* USER CODE BEGIN PD */

/* DUAL_CORE_BOOT_SYNC_SEQUENCE: Define for dual core boot synchronization    */
/*                             demonstration code based on hardware semaphore */
/* This define is present in both CM7/CM4 projects                            */
/* To comment when developping/debugging on a single core                     */
// #define DUAL_CORE_BOOT_SYNC_SEQUENCE

#if defined(DUAL_CORE_BOOT_SYNC_SEQUENCE)
#ifndef HSEM_ID_0
#define HSEM_ID_0 (0U) /* HW semaphore 0*/
#endif
#endif /* DUAL_CORE_BOOT_SYNC_SEQUENCE */

#define ACTUATOR_COUNT 6U

// --- Timing ---
#define CTRL_PERIOD_MS      10U     // encoder read + sync loop
#define PRINT_PERIOD_MS     100U    // UART print + speed window
#define BUTTON_DEBOUNCE_MS  200U

// --- Sync controller (tune these) ---
// Duties are given as a % of the PWM period, so they follow whatever ARR you set in CubeMX.
#define BASE_DUTY_PCT  82.0f    // nominal duty (headroom for the lagging legs)
#define DUTY_MIN_PCT   18.0f    // don't let a motor stall
#define DUTY_MAX_PCT   95.0f    // leaves PWM off-time for the driver's high side
#define I_LIMIT_PCT    23.5f    // max duty the I term can contribute (anti-windup)
#define KP          1.5f        // duty counts per tick of position error
#define KI          0.01f       // duty counts added per tick of error, every 10 ms
#define KD          0.0f        // leave at 0 to start (encoder ticks make D noisy)

// --- Safety ---
#define ERR_LIMIT   10000       // ticks: if any leg gets this far from the average, stop all

// --- UART transmit ring buffer (must be a power of two) ---
#define TX_BUF_SIZE 2048U

// --- Direction pins ---
// If you added M1_A ... M6_B labels in CubeMX these already exist (from main.h).
// If not, these fallbacks are used and the pins are configured in code (dir_pins_init).
#ifndef M1_A_Pin
#define DIR_PINS_FALLBACK
#define M1_A_GPIO_Port GPIOE
#define M1_A_Pin       GPIO_PIN_2
#define M1_B_GPIO_Port GPIOE
#define M1_B_Pin       GPIO_PIN_4
#define M2_A_GPIO_Port GPIOE
#define M2_A_Pin       GPIO_PIN_3
#define M2_B_GPIO_Port GPIOF
#define M2_B_Pin       GPIO_PIN_7
#define M3_A_GPIO_Port GPIOD
#define M3_A_Pin       GPIO_PIN_3
#define M3_B_GPIO_Port GPIOD
#define M3_B_Pin       GPIO_PIN_4
#define M4_A_GPIO_Port GPIOD
#define M4_A_Pin       GPIO_PIN_5
#define M4_B_GPIO_Port GPIOD
#define M4_B_Pin       GPIO_PIN_6
#define M5_A_GPIO_Port GPIOD
#define M5_A_Pin       GPIO_PIN_0
#define M5_B_GPIO_Port GPIOD
#define M5_B_Pin       GPIO_PIN_1
#define M6_A_GPIO_Port GPIOE
#define M6_A_Pin       GPIO_PIN_13
#define M6_B_GPIO_Port GPIOE
#define M6_B_Pin       GPIO_PIN_14
#endif
/* USER CODE END PD */

/* Private macro -------------------------------------------------------------*/
/* USER CODE BEGIN PM */

/* USER CODE END PM */

/* Private variables ---------------------------------------------------------*/

COM_InitTypeDef BspCOMInit;

FDCAN_HandleTypeDef hfdcan1;

TIM_HandleTypeDef htim1;
TIM_HandleTypeDef htim2;
TIM_HandleTypeDef htim3;
TIM_HandleTypeDef htim4;
TIM_HandleTypeDef htim5;
TIM_HandleTypeDef htim8;
TIM_HandleTypeDef htim12;
TIM_HandleTypeDef htim13;
TIM_HandleTypeDef htim14;
TIM_HandleTypeDef htim15;
TIM_HandleTypeDef htim16;

/* USER CODE BEGIN PV */
// states/buttons
static stewart_state motor_state = SLEEP_STANDBY;
volatile command_direction can_command;
static volatile uint8_t button_event = 0U;

// motors: leg N = H-bridge N + encoder N
static motor h_bridge[ACTUATOR_COUNT] = {
	{ // M1: PWM TIM16 CH1 (PF6), encoder TIM1
		.timer = &htim16, .channel = TIM_CHANNEL_1,
		.gpioportA = M1_A_GPIO_Port, .GPIOPinA = M1_A_Pin,
		.gpioportB = M1_B_GPIO_Port, .GPIOPinB = M1_B_Pin,
		.enc_timer = &htim1, .enc_invert = 1U
	},
	{ // M2: PWM TIM12 CH2 (PB15), encoder TIM2
		.timer = &htim12, .channel = TIM_CHANNEL_2,
		.gpioportA = M2_A_GPIO_Port, .GPIOPinA = M2_A_Pin,
		.gpioportB = M2_B_GPIO_Port, .GPIOPinB = M2_B_Pin,
		.enc_timer = &htim2, .enc_invert = 1U
	},
	{ // M3: PWM TIM15 CH1 (PE5), encoder TIM3
		.timer = &htim15, .channel = TIM_CHANNEL_1,
		.gpioportA = M3_A_GPIO_Port, .GPIOPinA = M3_A_Pin,
		.gpioportB = M3_B_GPIO_Port, .GPIOPinB = M3_B_Pin,
		.enc_timer = &htim3, .enc_invert = 1U
	},
	{ // M4: PWM TIM15 CH2 (PE6), encoder TIM4
		.timer = &htim15, .channel = TIM_CHANNEL_2,
		.gpioportA = M4_A_GPIO_Port, .GPIOPinA = M4_A_Pin,
		.gpioportB = M4_B_GPIO_Port, .GPIOPinB = M4_B_Pin,
		.enc_timer = &htim4, .enc_invert = 0U
	},
	{ // M5: PWM TIM13 CH1 (PF8), encoder TIM5 (PA0/PA1)
		.timer = &htim13, .channel = TIM_CHANNEL_1,
		.gpioportA = M5_A_GPIO_Port, .GPIOPinA = M5_A_Pin,
		.gpioportB = M5_B_GPIO_Port, .GPIOPinB = M5_B_Pin,
		.enc_timer = &htim5, .enc_invert = 1U
	},
	{ // M6: PWM TIM14 CH1 (PF9), encoder TIM8
		.timer = &htim14, .channel = TIM_CHANNEL_1,
		.gpioportA = M6_A_GPIO_Port, .GPIOPinA = M6_A_Pin,
		.gpioportB = M6_B_GPIO_Port, .GPIOPinB = M6_B_Pin,
		.enc_timer = &htim8, .enc_invert = 0U
	}
};

// Speeds array (magnitude of ticks per print window)
static volatile uint32_t speeds[ACTUATOR_COUNT];

// print timing
static uint32_t last_uart_print_ms = 0;

// per-leg sync state (for printing / tuning)
// sync enable flag
static volatile bool sync_enabled = true;
volatile bool command_flag = 0;

static int32_t sync_error[ACTUATOR_COUNT];
static int32_t duty_cmd[ACTUATOR_COUNT];
static float   i_acc[ACTUATOR_COUNT];
static int32_t err_prev[ACTUATOR_COUNT];
static uint8_t fault = 0U;          // 1 = stopped because a leg got too far from the others

// duty limits in timer counts (computed from the PWM period at start-up)
static int32_t duty_base, duty_min, duty_max;
static float   i_limit;

// UART transmit ring buffer (filled by uart_write, drained by uart_pump)
static uint8_t  tx_buf[TX_BUF_SIZE];
static uint16_t tx_head = 0U;
static uint16_t tx_tail = 0U;

/* USER CODE END PV */

/* Private function prototypes -----------------------------------------------*/
void SystemClock_Config(void);
static void MX_GPIO_Init(void);
static void MX_TIM1_Init(void);
static void MX_TIM2_Init(void);
static void MX_TIM3_Init(void);
static void MX_TIM4_Init(void);
static void MX_TIM8_Init(void);
static void MX_TIM12_Init(void);
static void MX_TIM13_Init(void);
static void MX_TIM14_Init(void);
static void MX_TIM15_Init(void);
static void MX_TIM16_Init(void);
static void MX_TIM5_Init(void);
static void MX_FDCAN1_Init(void);
/* USER CODE BEGIN PFP */
static void duty_limits_init(void);
static void dir_pins_init(void);
static void move_all_generic(command_direction direction);
static void motors_brake(void);
static void motors_sleep(void);
static minResult simple_findmin(const volatile uint32_t arr[], uint32_t length);
static uint16_t enc_read(const motor *m);
static void update_encoders(void);
static void sync_actuators(void);
static int32_t clamp_i32(int32_t x, int32_t lo, int32_t hi);
static void handle_button(void);
static void uart_write(const char *s, uint16_t n);
static void uart_pump(void);
static void print_status(const int32_t s[], minResult mn);
static void disable_sync();


/* USER CODE END PFP */

/* Private user code ---------------------------------------------------------*/
/* USER CODE BEGIN 0 */
static void duty_limits_init(void){
	// all PWM timers share the same ARR (set in CubeMX); use the first one
	uint32_t period = __HAL_TIM_GET_AUTORELOAD(h_bridge[0].timer) + 1U;
	duty_base = (int32_t)((float)period * BASE_DUTY_PCT / 100.0f);
	duty_min  = (int32_t)((float)period * DUTY_MIN_PCT  / 100.0f);
	duty_max  = (int32_t)((float)period * DUTY_MAX_PCT  / 100.0f);
	i_limit   = (float)period * I_LIMIT_PCT / 100.0f;
	for (uint8_t i = 0; i < ACTUATOR_COUNT; i++){
		duty_cmd[i] = duty_base;
	}
}

// Only does anything if the M*_A / M*_B pins were not created in CubeMX
static void dir_pins_init(void){
	__HAL_RCC_GPIOC_CLK_ENABLE();
	__HAL_RCC_GPIOD_CLK_ENABLE();
	__HAL_RCC_GPIOE_CLK_ENABLE();
	GPIO_InitTypeDef g = {0};
	g.Mode  = GPIO_MODE_OUTPUT_PP;
	g.Pull  = GPIO_NOPULL;
	g.Speed = GPIO_SPEED_FREQ_LOW;
	for (uint8_t i = 0; i < ACTUATOR_COUNT; i++){
		motor *m = &h_bridge[i];
		HAL_GPIO_WritePin(m->gpioportA, m->GPIOPinA, GPIO_PIN_RESET);
		HAL_GPIO_WritePin(m->gpioportB, m->GPIOPinB, GPIO_PIN_RESET);
		g.Pin = m->GPIOPinA;
		HAL_GPIO_Init(m->gpioportA, &g);
		g.Pin = m->GPIOPinB;
		HAL_GPIO_Init(m->gpioportB, &g);
	}
}

static void move_all_generic(command_direction direction){
	// fresh PID state each move (err sign flips between extend and retract)
	for (uint8_t i = 0; i < ACTUATOR_COUNT; i++){
		i_acc[i] = 0.0f;
		err_prev[i] = 0;
		sync_error[i] = 0;
		duty_cmd[i] = duty_base;
	}

	for (uint8_t i = 0; i < ACTUATOR_COUNT; i++){
		motor *m = &h_bridge[i];

		// every move starts all legs at the same duty; sync adjusts from there
		__HAL_TIM_SET_COMPARE(m->timer, m->channel, (uint32_t)duty_base);

		if (direction == GO){
			m->gpioportA->BSRR = (uint32_t)m->GPIOPinA;          // Set A
			m->gpioportB->BSRR = (uint32_t)m->GPIOPinB << 16U;   // Reset B
		}
		if (direction == REVERSE){
			m->gpioportA->BSRR = (uint32_t)m->GPIOPinA << 16U;   // Reset A
			m->gpioportB->BSRR = (uint32_t)m->GPIOPinB;          // Set B
		}
		HAL_TIM_PWM_Start(m->timer, m->channel);
	}
}

static void motors_sleep(void){
	for (uint8_t i = 0; i < ACTUATOR_COUNT; i++){
		motor *m = &h_bridge[i];
		HAL_TIM_PWM_Stop(m->timer, m->channel);
	}
}

static void motors_brake(void){
	for (uint8_t i = 0; i < ACTUATOR_COUNT; i++){
		motor *m = &h_bridge[i];
		m->gpioportA->BSRR = (uint32_t)m->GPIOPinA;   // Set A
		m->gpioportB->BSRR = (uint32_t)m->GPIOPinB;   // Set B
	}
}

static minResult simple_findmin(const volatile uint32_t arr[], uint32_t length){
	minResult min = {
		.idx = 0,
		.value = arr[0]
	};

	for (uint32_t i = 1; i < length; i++){
		if (arr[i] < min.value){
			min.idx = i;
			min.value = arr[i];
		}
	}
	return min;
}

// Raw 16-bit counter of this leg's encoder
static uint16_t enc_read(const motor *m){
	// TIM2 and TIM5 are 32-bit: the low 16 bits wrap consistently, so the cast is safe
	return (uint16_t)__HAL_TIM_GET_COUNTER(m->enc_timer);
}

static void update_encoders(void){
	for (uint8_t i = 0; i < ACTUATOR_COUNT; i++){
		motor *m = &h_bridge[i];
		uint16_t now = enc_read(m);
		int16_t delta = (int16_t)(now - m->enc_last);   // handles 16-bit wraparound
		m->enc_last = now;

		if (m->enc_invert){
			delta = (int16_t)(-delta);
		}

		m->position_ticks += delta;
		m->speed_ticks    += delta;
	}
}

static int32_t clamp_i32(int32_t x, int32_t lo, int32_t hi){
	if (x < lo) return lo;
	if (x > hi) return hi;
	return x;
}

// Position sync for six legs: each leg is compared with the AVERAGE position.
// A leg ahead of the average is slowed, a leg behind is sped up (PID + anti-windup, one PID per leg).
static void sync_actuators(void){
	if (motor_state != FORWARD && motor_state != BACKWARD) return;

	int32_t sum = 0;
	for (uint8_t i = 0; i < ACTUATOR_COUNT; i++){
		sum += h_bridge[i].position_ticks;
	}
	int32_t mean = sum / (int32_t)ACTUATOR_COUNT;

	// Safety: any leg too far from the average -> stop all
	for (uint8_t i = 0; i < ACTUATOR_COUNT; i++){
		int32_t dev = h_bridge[i].position_ticks - mean;
		if (dev > ERR_LIMIT || dev < -ERR_LIMIT){
			motors_sleep();
			motor_state = SLEEP_STANDBY;
			fault = 1U;
			return;
		}
	}

	for (uint8_t i = 0; i < ACTUATOR_COUNT; i++){
		int32_t raw = h_bridge[i].position_ticks - mean;       // >0 = ahead of average (extending)
		int32_t err = (motor_state == BACKWARD) ? -raw : raw;  // retracting: "ahead" = smaller position

		// P and D
		float p_term = KP * (float)err;
		float d_term = KD * (float)(err - err_prev[i]);
		err_prev[i] = err;

		// Tentative integral (hard cap kept as a backstop)
		float i_new = i_acc[i] + KI * (float)err;
		if (i_new >  i_limit) i_new =  i_limit;
		if (i_new < -i_limit) i_new = -i_limit;

		// Would this output saturate this leg?
		int32_t u_try = (int32_t)(p_term + i_new + d_term);
		int32_t d_try = duty_base - u_try;
		uint8_t sat_low  = (d_try < duty_min);   // leader already pushed to the floor
		uint8_t sat_high = (d_try > duty_max);   // laggard already pushed to the ceiling

		// Anti-windup (conditional integration)
		if (!((sat_low && err > 0) || (sat_high && err < 0))){
			i_acc[i] = i_new;
		}

		int32_t u    = (int32_t)(p_term + i_acc[i] + d_term);
		int32_t duty = clamp_i32(duty_base - u, duty_min, duty_max);

		sync_error[i] = err;
		duty_cmd[i]   = duty;
		__HAL_TIM_SET_COMPARE(h_bridge[i].timer, h_bridge[i].channel, (uint32_t)duty);
	}
}

// ---- UART: non-blocking transmit through a ring buffer (no printf, no interrupts, no DMA) ----
static uint16_t tx_free(void){
	return (uint16_t)((tx_tail - tx_head - 1U) & (TX_BUF_SIZE - 1U));
}

static void uart_write(const char *s, uint16_t n){
	for (uint16_t i = 0; i < n; i++){
		tx_buf[tx_head] = (uint8_t)s[i];
		tx_head = (uint16_t)((tx_head + 1U) & (TX_BUF_SIZE - 1U));
	}
}

// call every main-loop pass: moves bytes into the UART while it has room, never waits
static void uart_pump(void){
	UART_HandleTypeDef *u = &hcom_uart[COM1];
	while (tx_tail != tx_head && __HAL_UART_GET_FLAG(u, UART_FLAG_TXE)){
		u->Instance->TDR = tx_buf[tx_tail];
		tx_tail = (uint16_t)((tx_tail + 1U) & (TX_BUF_SIZE - 1U));
	}
}

// Rewrites the same 5 status lines (cursor sits at the end of the last line)
static void print_status(const int32_t s[], minResult mn){
	char b[512];
	int n = snprintf(b, sizeof(b),
		"\033[4A"
		"\r\033[2K"
		"speed: %6ld %6ld %6ld %6ld %6ld %6ld\r\n"
		"\r\033[2K"
		"min speed=%6lu  motor index=%lu\r\n"
		"\r\033[2K"
		"pos:   %8ld %8ld %8ld %8ld %8ld %8ld\r\n"
		"\r\033[2K"
		"err:   %6ld %6ld %6ld %6ld %6ld %6ld\r\n"
		"\r\033[2K"
		"duty:  %5ld %5ld %5ld %5ld %5ld %5ld  %s",
		(long)s[0], (long)s[1], (long)s[2], (long)s[3], (long)s[4], (long)s[5],
		(unsigned long)mn.value, (unsigned long)mn.idx,
		(long)h_bridge[0].position_ticks, (long)h_bridge[1].position_ticks,
		(long)h_bridge[2].position_ticks, (long)h_bridge[3].position_ticks,
		(long)h_bridge[4].position_ticks, (long)h_bridge[5].position_ticks,
		(long)sync_error[0], (long)sync_error[1], (long)sync_error[2],
		(long)sync_error[3], (long)sync_error[4], (long)sync_error[5],
		(long)duty_cmd[0], (long)duty_cmd[1], (long)duty_cmd[2],
		(long)duty_cmd[3], (long)duty_cmd[4], (long)duty_cmd[5],
		(motor_state == HOMING) ? "HOMING (press when all retracted)" :
		fault ? "FAULT: press to home" : "");

	// drop this frame rather than ever blocking the control loop
	if (n > 0 && (size_t)n < sizeof(b) && tx_free() >=	 (uint16_t)n){
		uart_write(b, (uint16_t)n);
	}
}

// Button: step through motor states
static void handle_button(void){
	if (fault && motor_state == SLEEP_STANDBY){
		// after a fault: retract all open-loop until they sit on their end stops
		motor_state = HOMING;
		move_all_generic(REVERSE);
	}
	else if (motor_state == HOMING){
		// all fully retracted: stop and call this position zero
		motors_sleep();
		for (uint8_t i = 0; i < ACTUATOR_COUNT; i++){
			h_bridge[i].position_ticks = 0;
		}
		fault = 0U;
		motor_state = SLEEP_STANDBY;
	}
	else switch (motor_state){
		case SLEEP_STANDBY:
			motor_state = FORWARD;
			move_all_generic(GO);
			break;

		case FORWARD:
			motor_state = BRAKE;
			motors_brake();
			break;

		case BRAKE:
			motor_state = BACKWARD;
			move_all_generic(REVERSE);
			break;

		case BACKWARD:
		default:
			motor_state = SLEEP_STANDBY;
			motors_sleep();
			break;
	}
}

static void disable_sync(){
	sync_enabled = false;
}

static FDCAN_TxHeaderTypeDef stopped = {
    .Identifier          = 0x01FU,
    .IdType              = FDCAN_STANDARD_ID,
    .TxFrameType         = FDCAN_DATA_FRAME,
    .DataLength          = FDCAN_DLC_BYTES_1,
    .ErrorStateIndicator = FDCAN_ESI_ACTIVE,
    .BitRateSwitch       = FDCAN_BRS_OFF,
    .FDFormat            = FDCAN_CLASSIC_CAN,
    .TxEventFifoControl  = FDCAN_NO_TX_EVENTS,
    .MessageMarker       = 0U,
};
static FDCAN_TxHeaderTypeDef started = {
    .Identifier          = 0x02FU,
    .IdType              = FDCAN_STANDARD_ID,
    .TxFrameType         = FDCAN_DATA_FRAME,
    .DataLength          = FDCAN_DLC_BYTES_1,
    .ErrorStateIndicator = FDCAN_ESI_ACTIVE,
    .BitRateSwitch       = FDCAN_BRS_OFF,
    .FDFormat            = FDCAN_CLASSIC_CAN,
    .TxEventFifoControl  = FDCAN_NO_TX_EVENTS,
    .MessageMarker       = 0U,
};

uint8_t feedback_data[1];
/* USER CODE END 0 */

/**
  * @brief  The application entry point.
  * @retval int
  */
int main(void)
{

  /* USER CODE BEGIN 1 */

  /* USER CODE END 1 */
/* USER CODE BEGIN Boot_Mode_Sequence_0 */
#if defined(DUAL_CORE_BOOT_SYNC_SEQUENCE)
  int32_t timeout;
#endif /* DUAL_CORE_BOOT_SYNC_SEQUENCE */
/* USER CODE END Boot_Mode_Sequence_0 */

/* USER CODE BEGIN Boot_Mode_Sequence_1 */
#if defined(DUAL_CORE_BOOT_SYNC_SEQUENCE)
  /* Wait until CPU2 boots and enters in stop mode or timeout*/
  timeout = 0xFFFF;
  while((__HAL_RCC_GET_FLAG(RCC_FLAG_D2CKRDY) != RESET) && (timeout-- > 0));
  if ( timeout < 0 )
  {
  Error_Handler();
  }
#endif /* DUAL_CORE_BOOT_SYNC_SEQUENCE */
/* USER CODE END Boot_Mode_Sequence_1 */
  /* MCU Configuration--------------------------------------------------------*/

  /* Reset of all peripherals, Initializes the Flash interface and the Systick. */
  HAL_Init();

  /* USER CODE BEGIN Init */

  /* USER CODE END Init */

  /* Configure the system clock */
  SystemClock_Config();
/* USER CODE BEGIN Boot_Mode_Sequence_2 */
#if defined(DUAL_CORE_BOOT_SYNC_SEQUENCE)
/* When system initialization is finished, Cortex-M7 will release Cortex-M4 by means of
HSEM notification */
/*HW semaphore Clock enable*/
__HAL_RCC_HSEM_CLK_ENABLE();
/*Take HSEM */
HAL_HSEM_FastTake(HSEM_ID_0);
/*Release HSEM in order to notify the CPU2(CM4)*/
HAL_HSEM_Release(HSEM_ID_0,0);
/* wait until CPU2 wakes up from stop mode */
timeout = 0xFFFF;
while((__HAL_RCC_GET_FLAG(RCC_FLAG_D2CKRDY) == RESET) && (timeout-- > 0));
if ( timeout < 0 )
{
Error_Handler();
}
#endif /* DUAL_CORE_BOOT_SYNC_SEQUENCE */
/* USER CODE END Boot_Mode_Sequence_2 */

  /* USER CODE BEGIN SysInit */

  /* USER CODE END SysInit */

  /* Initialize all configured peripherals */
  MX_GPIO_Init();
  MX_TIM1_Init();
  MX_TIM2_Init();
  MX_TIM3_Init();
  MX_TIM4_Init();
  MX_TIM8_Init();
  MX_TIM12_Init();
  MX_TIM13_Init();
  MX_TIM14_Init();
  MX_TIM15_Init();
  MX_TIM16_Init();
  MX_TIM5_Init();
  MX_FDCAN1_Init();
  /* USER CODE BEGIN 2 */

  duty_limits_init();
  dir_pins_init();

  // encoders: six timers in encoder mode (TIM1, 2, 3, 4, 5, 8)
  if (HAL_TIM_Encoder_Start(&htim1, TIM_CHANNEL_ALL) != HAL_OK) Error_Handler();
  if (HAL_TIM_Encoder_Start(&htim2, TIM_CHANNEL_ALL) != HAL_OK) Error_Handler();
  if (HAL_TIM_Encoder_Start(&htim3, TIM_CHANNEL_ALL) != HAL_OK) Error_Handler();
  if (HAL_TIM_Encoder_Start(&htim4, TIM_CHANNEL_ALL) != HAL_OK) Error_Handler();
  if (HAL_TIM_Encoder_Start(&htim8, TIM_CHANNEL_ALL) != HAL_OK) Error_Handler();
  if (HAL_TIM_Encoder_Start(&htim5, TIM_CHANNEL_ALL) != HAL_OK) Error_Handler();
  for (uint8_t i = 0; i < ACTUATOR_COUNT; i++)
      h_bridge[i].enc_last = enc_read(&h_bridge[i]);

  /* USER CODE END 2 */

  /* Initialize leds */
  BSP_LED_Init(LED_GREEN);
  BSP_LED_Init(LED_YELLOW);
  BSP_LED_Init(LED_RED);

  /* Initialize USER push-button, will be used to trigger an interrupt each time it's pressed.*/
  BSP_PB_Init(BUTTON_USER, BUTTON_MODE_EXTI);

  /* Initialize COM1 port (115200, 8 bits (7-bit data + 1 stop bit), no parity */
  BspCOMInit.BaudRate   = 115200;
  BspCOMInit.WordLength = COM_WORDLENGTH_8B;
  BspCOMInit.StopBits   = COM_STOPBITS_1;
  BspCOMInit.Parity     = COM_PARITY_NONE;
  BspCOMInit.HwFlowCtl  = COM_HWCONTROL_NONE;
  if (BSP_COM_Init(COM1, &BspCOMInit) != BSP_ERROR_NONE)
  {
    Error_Handler();
  }

  /* Infinite loop */
  /* USER CODE BEGIN WHILE */
  minResult current_minSpeed = {0};
  uint32_t last_enc_ms = 0;
  uint32_t last_button_ms = 0U - BUTTON_DEBOUNCE_MS;

  // Banner + 4 blank lines. The status block then rewrites 5 lines upward from the cursor.
  static const char banner[] = "\r\nSTM32H755 six-leg sync started/reset\r\n\r\n\r\n\r\n\r\n";
  uart_write(banner, (uint16_t)(sizeof(banner) - 1U));



  while (1)
  {

	  uint32_t now = HAL_GetTick();

	  // drain the UART buffer (never waits)
	  uart_pump();

	  //------------------- Read encoders + sync every 10 ms ----------------------
	  if ((uint32_t)(now - last_enc_ms) >= CTRL_PERIOD_MS)
	  {
		  last_enc_ms = now;
		  update_encoders();
		  if (sync_enabled){
			  sync_actuators();
		  }
	  }

	  //------------------- Print every 100 ms (updates the same 5 lines) ----------------------
	  if ((uint32_t)(now - last_uart_print_ms) >= PRINT_PERIOD_MS)
	  {
		  last_uart_print_ms = now;

		  // grab speed (ticks per 100 ms, signed) and reset for the next window
		  int32_t s[ACTUATOR_COUNT];
		  for (uint8_t i = 0; i < ACTUATOR_COUNT; i++){
			  s[i] = h_bridge[i].speed_ticks;
			  h_bridge[i].speed_ticks = 0;
			  speeds[i] = (uint32_t)((s[i] < 0) ? -s[i] : s[i]);
		  }
		  // findmin compares magnitudes, so it works extending or retracting
		  current_minSpeed = simple_findmin(speeds, ACTUATOR_COUNT);
		  print_status(s, current_minSpeed);
	  }

	  //------------------- Button: step through motor states (debounced) ----------------------
	  if (command_flag) {
	      switch (can_command) {
	          case STOP:
	        	  feedback_data[0] = 0;
	        	  motor_state = BRAKE;
	              HAL_FDCAN_AddMessageToTxFifoQ(&hfdcan1, &stopped, feedback_data);
	              motors_brake();

	              break;

	          case GO:
	        	  feedback_data[0] = 1;
	        	  motor_state = FORWARD;
	        	  HAL_FDCAN_AddMessageToTxFifoQ(&hfdcan1, &started, feedback_data+1);
	              move_all_generic(GO);

	              break;

	          default:
	              break;
	      }

	      BSP_LED_Toggle(LED_GREEN);
	      command_flag = 0;
	      can_command = CLEAR;
	  }

	  if (button_event)
	  {
		  button_event = 0U;
		  if ((uint32_t)(now - last_button_ms) >= BUTTON_DEBOUNCE_MS)
		  {
			  last_button_ms = now;
			  handle_button();
		  }
	  }

    /* USER CODE END WHILE */

    /* USER CODE BEGIN 3 */
  }
  /* USER CODE END 3 */
}

/**
  * @brief System Clock Configuration
  * @retval None
  */
void SystemClock_Config(void)
{
  RCC_OscInitTypeDef RCC_OscInitStruct = {0};
  RCC_ClkInitTypeDef RCC_ClkInitStruct = {0};

  /** Supply configuration update enable
  */
  HAL_PWREx_ConfigSupply(PWR_DIRECT_SMPS_SUPPLY);

  /** Configure the main internal regulator output voltage
  */
  __HAL_PWR_VOLTAGESCALING_CONFIG(PWR_REGULATOR_VOLTAGE_SCALE3);

  while(!__HAL_PWR_GET_FLAG(PWR_FLAG_VOSRDY)) {}

  /** Initializes the RCC Oscillators according to the specified parameters
  * in the RCC_OscInitTypeDef structure.
  */
  RCC_OscInitStruct.OscillatorType = RCC_OSCILLATORTYPE_HSI;
  RCC_OscInitStruct.HSIState = RCC_HSI_DIV1;
  RCC_OscInitStruct.HSICalibrationValue = RCC_HSICALIBRATION_DEFAULT;
  RCC_OscInitStruct.PLL.PLLState = RCC_PLL_ON;
  RCC_OscInitStruct.PLL.PLLSource = RCC_PLLSOURCE_HSI;
  RCC_OscInitStruct.PLL.PLLM = 4;
  RCC_OscInitStruct.PLL.PLLN = 10;
  RCC_OscInitStruct.PLL.PLLP = 2;
  RCC_OscInitStruct.PLL.PLLQ = 5;
  RCC_OscInitStruct.PLL.PLLR = 2;
  RCC_OscInitStruct.PLL.PLLRGE = RCC_PLL1VCIRANGE_3;
  RCC_OscInitStruct.PLL.PLLVCOSEL = RCC_PLL1VCOMEDIUM;
  RCC_OscInitStruct.PLL.PLLFRACN = 0;
  if (HAL_RCC_OscConfig(&RCC_OscInitStruct) != HAL_OK)
  {
    Error_Handler();
  }

  /** Initializes the CPU, AHB and APB buses clocks
  */
  RCC_ClkInitStruct.ClockType = RCC_CLOCKTYPE_HCLK|RCC_CLOCKTYPE_SYSCLK
                              |RCC_CLOCKTYPE_PCLK1|RCC_CLOCKTYPE_PCLK2
                              |RCC_CLOCKTYPE_D3PCLK1|RCC_CLOCKTYPE_D1PCLK1;
  RCC_ClkInitStruct.SYSCLKSource = RCC_SYSCLKSOURCE_HSI;
  RCC_ClkInitStruct.SYSCLKDivider = RCC_SYSCLK_DIV1;
  RCC_ClkInitStruct.AHBCLKDivider = RCC_HCLK_DIV1;
  RCC_ClkInitStruct.APB3CLKDivider = RCC_APB3_DIV1;
  RCC_ClkInitStruct.APB1CLKDivider = RCC_APB1_DIV2;
  RCC_ClkInitStruct.APB2CLKDivider = RCC_APB2_DIV1;
  RCC_ClkInitStruct.APB4CLKDivider = RCC_APB4_DIV1;

  if (HAL_RCC_ClockConfig(&RCC_ClkInitStruct, FLASH_LATENCY_1) != HAL_OK)
  {
    Error_Handler();
  }
}

/**
  * @brief FDCAN1 Initialization Function
  * @param None
  * @retval None
  */
static void MX_FDCAN1_Init(void)
{

  /* USER CODE BEGIN FDCAN1_Init 0 */

  /* USER CODE END FDCAN1_Init 0 */

  /* USER CODE BEGIN FDCAN1_Init 1 */

  /* USER CODE END FDCAN1_Init 1 */
  hfdcan1.Instance = FDCAN1;
  hfdcan1.Init.FrameFormat = FDCAN_FRAME_CLASSIC;
  hfdcan1.Init.Mode = FDCAN_MODE_NORMAL;
  hfdcan1.Init.AutoRetransmission = DISABLE;
  hfdcan1.Init.TransmitPause = DISABLE;
  hfdcan1.Init.ProtocolException = DISABLE;
  hfdcan1.Init.NominalPrescaler = 1;
  hfdcan1.Init.NominalSyncJumpWidth = 1;
  hfdcan1.Init.NominalTimeSeg1 = 205;
  hfdcan1.Init.NominalTimeSeg2 = 50;
  hfdcan1.Init.DataPrescaler = 1;
  hfdcan1.Init.DataSyncJumpWidth = 1;
  hfdcan1.Init.DataTimeSeg1 = 1;
  hfdcan1.Init.DataTimeSeg2 = 1;
  hfdcan1.Init.MessageRAMOffset = 0;
  hfdcan1.Init.StdFiltersNbr = 1;
  hfdcan1.Init.ExtFiltersNbr = 0;
  hfdcan1.Init.RxFifo0ElmtsNbr = 8;
  hfdcan1.Init.RxFifo0ElmtSize = FDCAN_DATA_BYTES_8;
  hfdcan1.Init.RxFifo1ElmtsNbr = 0;
  hfdcan1.Init.RxFifo1ElmtSize = FDCAN_DATA_BYTES_8;
  hfdcan1.Init.RxBuffersNbr = 0;
  hfdcan1.Init.RxBufferSize = FDCAN_DATA_BYTES_8;
  hfdcan1.Init.TxEventsNbr = 0;
  hfdcan1.Init.TxBuffersNbr = 0;
  hfdcan1.Init.TxFifoQueueElmtsNbr = 2;
  hfdcan1.Init.TxFifoQueueMode = FDCAN_TX_FIFO_OPERATION;
  hfdcan1.Init.TxElmtSize = FDCAN_DATA_BYTES_8;
  if (HAL_FDCAN_Init(&hfdcan1) != HAL_OK)
  {
    Error_Handler();
  }
  /* USER CODE BEGIN FDCAN1_Init 2 */
  FDCAN_FilterTypeDef stewart_commands = {
      .IdType       = FDCAN_STANDARD_ID,
      .FilterIndex  = 0,
      .FilterType   = FDCAN_FILTER_MASK,
      .FilterConfig = FDCAN_FILTER_TO_RXFIFO0,
      .FilterID1    = 0x001, // Target CAN ID
      .FilterID2    = 0x7F8  // Filter Mask (0111 1111 1000)
  };

  //dont really get what each of these do chat told me to add
  if (HAL_FDCAN_ConfigFilter(&hfdcan1, &stewart_commands) != HAL_OK) {
      Error_Handler();
  }
  if (HAL_FDCAN_Start(&hfdcan1) != HAL_OK) {Error_Handler();}

  if (HAL_FDCAN_ActivateNotification(&hfdcan1,FDCAN_IT_RX_FIFO0_NEW_MESSAGE, 0U) != HAL_OK) {Error_Handler();}

  /* USER CODE END FDCAN1_Init 2 */

}

/**
  * @brief TIM1 Initialization Function
  * @param None
  * @retval None
  */
static void MX_TIM1_Init(void)
{

  /* USER CODE BEGIN TIM1_Init 0 */

  /* USER CODE END TIM1_Init 0 */

  TIM_Encoder_InitTypeDef sConfig = {0};
  TIM_MasterConfigTypeDef sMasterConfig = {0};

  /* USER CODE BEGIN TIM1_Init 1 */

  /* USER CODE END TIM1_Init 1 */
  htim1.Instance = TIM1;
  htim1.Init.Prescaler = 0;
  htim1.Init.CounterMode = TIM_COUNTERMODE_UP;
  htim1.Init.Period = 65535;
  htim1.Init.ClockDivision = TIM_CLOCKDIVISION_DIV1;
  htim1.Init.RepetitionCounter = 0;
  htim1.Init.AutoReloadPreload = TIM_AUTORELOAD_PRELOAD_DISABLE;
  sConfig.EncoderMode = TIM_ENCODERMODE_TI12;
  sConfig.IC1Polarity = TIM_ICPOLARITY_RISING;
  sConfig.IC1Selection = TIM_ICSELECTION_DIRECTTI;
  sConfig.IC1Prescaler = TIM_ICPSC_DIV1;
  sConfig.IC1Filter = 6;
  sConfig.IC2Polarity = TIM_ICPOLARITY_RISING;
  sConfig.IC2Selection = TIM_ICSELECTION_DIRECTTI;
  sConfig.IC2Prescaler = TIM_ICPSC_DIV1;
  sConfig.IC2Filter = 6;
  if (HAL_TIM_Encoder_Init(&htim1, &sConfig) != HAL_OK)
  {
    Error_Handler();
  }
  sMasterConfig.MasterOutputTrigger = TIM_TRGO_RESET;
  sMasterConfig.MasterOutputTrigger2 = TIM_TRGO2_RESET;
  sMasterConfig.MasterSlaveMode = TIM_MASTERSLAVEMODE_DISABLE;
  if (HAL_TIMEx_MasterConfigSynchronization(&htim1, &sMasterConfig) != HAL_OK)
  {
    Error_Handler();
  }
  /* USER CODE BEGIN TIM1_Init 2 */

  /* USER CODE END TIM1_Init 2 */

}

/**
  * @brief TIM2 Initialization Function
  * @param None
  * @retval None
  */
static void MX_TIM2_Init(void)
{

  /* USER CODE BEGIN TIM2_Init 0 */

  /* USER CODE END TIM2_Init 0 */

  TIM_Encoder_InitTypeDef sConfig = {0};
  TIM_MasterConfigTypeDef sMasterConfig = {0};

  /* USER CODE BEGIN TIM2_Init 1 */

  /* USER CODE END TIM2_Init 1 */
  htim2.Instance = TIM2;
  htim2.Init.Prescaler = 0;
  htim2.Init.CounterMode = TIM_COUNTERMODE_UP;
  htim2.Init.Period = 4294967295;
  htim2.Init.ClockDivision = TIM_CLOCKDIVISION_DIV1;
  htim2.Init.AutoReloadPreload = TIM_AUTORELOAD_PRELOAD_DISABLE;
  sConfig.EncoderMode = TIM_ENCODERMODE_TI12;
  sConfig.IC1Polarity = TIM_ICPOLARITY_RISING;
  sConfig.IC1Selection = TIM_ICSELECTION_DIRECTTI;
  sConfig.IC1Prescaler = TIM_ICPSC_DIV1;
  sConfig.IC1Filter = 6;
  sConfig.IC2Polarity = TIM_ICPOLARITY_RISING;
  sConfig.IC2Selection = TIM_ICSELECTION_DIRECTTI;
  sConfig.IC2Prescaler = TIM_ICPSC_DIV1;
  sConfig.IC2Filter = 6;
  if (HAL_TIM_Encoder_Init(&htim2, &sConfig) != HAL_OK)
  {
    Error_Handler();
  }
  sMasterConfig.MasterOutputTrigger = TIM_TRGO_RESET;
  sMasterConfig.MasterSlaveMode = TIM_MASTERSLAVEMODE_DISABLE;
  if (HAL_TIMEx_MasterConfigSynchronization(&htim2, &sMasterConfig) != HAL_OK)
  {
    Error_Handler();
  }
  /* USER CODE BEGIN TIM2_Init 2 */

  /* USER CODE END TIM2_Init 2 */

}

/**
  * @brief TIM3 Initialization Function
  * @param None
  * @retval None
  */
static void MX_TIM3_Init(void)
{

  /* USER CODE BEGIN TIM3_Init 0 */

  /* USER CODE END TIM3_Init 0 */

  TIM_Encoder_InitTypeDef sConfig = {0};
  TIM_MasterConfigTypeDef sMasterConfig = {0};

  /* USER CODE BEGIN TIM3_Init 1 */

  /* USER CODE END TIM3_Init 1 */
  htim3.Instance = TIM3;
  htim3.Init.Prescaler = 0;
  htim3.Init.CounterMode = TIM_COUNTERMODE_UP;
  htim3.Init.Period = 65535;
  htim3.Init.ClockDivision = TIM_CLOCKDIVISION_DIV1;
  htim3.Init.AutoReloadPreload = TIM_AUTORELOAD_PRELOAD_DISABLE;
  sConfig.EncoderMode = TIM_ENCODERMODE_TI12;
  sConfig.IC1Polarity = TIM_ICPOLARITY_RISING;
  sConfig.IC1Selection = TIM_ICSELECTION_DIRECTTI;
  sConfig.IC1Prescaler = TIM_ICPSC_DIV1;
  sConfig.IC1Filter = 6;
  sConfig.IC2Polarity = TIM_ICPOLARITY_RISING;
  sConfig.IC2Selection = TIM_ICSELECTION_DIRECTTI;
  sConfig.IC2Prescaler = TIM_ICPSC_DIV1;
  sConfig.IC2Filter = 6;
  if (HAL_TIM_Encoder_Init(&htim3, &sConfig) != HAL_OK)
  {
    Error_Handler();
  }
  sMasterConfig.MasterOutputTrigger = TIM_TRGO_RESET;
  sMasterConfig.MasterSlaveMode = TIM_MASTERSLAVEMODE_DISABLE;
  if (HAL_TIMEx_MasterConfigSynchronization(&htim3, &sMasterConfig) != HAL_OK)
  {
    Error_Handler();
  }
  /* USER CODE BEGIN TIM3_Init 2 */

  /* USER CODE END TIM3_Init 2 */

}

/**
  * @brief TIM4 Initialization Function
  * @param None
  * @retval None
  */
static void MX_TIM4_Init(void)
{

  /* USER CODE BEGIN TIM4_Init 0 */

  /* USER CODE END TIM4_Init 0 */

  TIM_Encoder_InitTypeDef sConfig = {0};
  TIM_MasterConfigTypeDef sMasterConfig = {0};

  /* USER CODE BEGIN TIM4_Init 1 */

  /* USER CODE END TIM4_Init 1 */
  htim4.Instance = TIM4;
  htim4.Init.Prescaler = 0;
  htim4.Init.CounterMode = TIM_COUNTERMODE_UP;
  htim4.Init.Period = 65535;
  htim4.Init.ClockDivision = TIM_CLOCKDIVISION_DIV1;
  htim4.Init.AutoReloadPreload = TIM_AUTORELOAD_PRELOAD_DISABLE;
  sConfig.EncoderMode = TIM_ENCODERMODE_TI12;
  sConfig.IC1Polarity = TIM_ICPOLARITY_RISING;
  sConfig.IC1Selection = TIM_ICSELECTION_DIRECTTI;
  sConfig.IC1Prescaler = TIM_ICPSC_DIV1;
  sConfig.IC1Filter = 6;
  sConfig.IC2Polarity = TIM_ICPOLARITY_RISING;
  sConfig.IC2Selection = TIM_ICSELECTION_DIRECTTI;
  sConfig.IC2Prescaler = TIM_ICPSC_DIV1;
  sConfig.IC2Filter = 6;
  if (HAL_TIM_Encoder_Init(&htim4, &sConfig) != HAL_OK)
  {
    Error_Handler();
  }
  sMasterConfig.MasterOutputTrigger = TIM_TRGO_RESET;
  sMasterConfig.MasterSlaveMode = TIM_MASTERSLAVEMODE_DISABLE;
  if (HAL_TIMEx_MasterConfigSynchronization(&htim4, &sMasterConfig) != HAL_OK)
  {
    Error_Handler();
  }
  /* USER CODE BEGIN TIM4_Init 2 */

  /* USER CODE END TIM4_Init 2 */

}

/**
  * @brief TIM5 Initialization Function
  * @param None
  * @retval None
  */
static void MX_TIM5_Init(void)
{

  /* USER CODE BEGIN TIM5_Init 0 */

  /* USER CODE END TIM5_Init 0 */

  TIM_Encoder_InitTypeDef sConfig = {0};
  TIM_MasterConfigTypeDef sMasterConfig = {0};

  /* USER CODE BEGIN TIM5_Init 1 */

  /* USER CODE END TIM5_Init 1 */
  htim5.Instance = TIM5;
  htim5.Init.Prescaler = 0;
  htim5.Init.CounterMode = TIM_COUNTERMODE_UP;
  htim5.Init.Period = 4294967295;
  htim5.Init.ClockDivision = TIM_CLOCKDIVISION_DIV1;
  htim5.Init.AutoReloadPreload = TIM_AUTORELOAD_PRELOAD_DISABLE;
  sConfig.EncoderMode = TIM_ENCODERMODE_TI12;
  sConfig.IC1Polarity = TIM_ICPOLARITY_RISING;
  sConfig.IC1Selection = TIM_ICSELECTION_DIRECTTI;
  sConfig.IC1Prescaler = TIM_ICPSC_DIV1;
  sConfig.IC1Filter = 6;
  sConfig.IC2Polarity = TIM_ICPOLARITY_RISING;
  sConfig.IC2Selection = TIM_ICSELECTION_DIRECTTI;
  sConfig.IC2Prescaler = TIM_ICPSC_DIV1;
  sConfig.IC2Filter = 6;
  if (HAL_TIM_Encoder_Init(&htim5, &sConfig) != HAL_OK)
  {
    Error_Handler();
  }
  sMasterConfig.MasterOutputTrigger = TIM_TRGO_RESET;
  sMasterConfig.MasterSlaveMode = TIM_MASTERSLAVEMODE_DISABLE;
  if (HAL_TIMEx_MasterConfigSynchronization(&htim5, &sMasterConfig) != HAL_OK)
  {
    Error_Handler();
  }
  /* USER CODE BEGIN TIM5_Init 2 */

  /* USER CODE END TIM5_Init 2 */

}

/**
  * @brief TIM8 Initialization Function
  * @param None
  * @retval None
  */
static void MX_TIM8_Init(void)
{

  /* USER CODE BEGIN TIM8_Init 0 */

  /* USER CODE END TIM8_Init 0 */

  TIM_Encoder_InitTypeDef sConfig = {0};
  TIM_MasterConfigTypeDef sMasterConfig = {0};

  /* USER CODE BEGIN TIM8_Init 1 */

  /* USER CODE END TIM8_Init 1 */
  htim8.Instance = TIM8;
  htim8.Init.Prescaler = 0;
  htim8.Init.CounterMode = TIM_COUNTERMODE_UP;
  htim8.Init.Period = 65535;
  htim8.Init.ClockDivision = TIM_CLOCKDIVISION_DIV1;
  htim8.Init.RepetitionCounter = 0;
  htim8.Init.AutoReloadPreload = TIM_AUTORELOAD_PRELOAD_DISABLE;
  sConfig.EncoderMode = TIM_ENCODERMODE_TI12;
  sConfig.IC1Polarity = TIM_ICPOLARITY_RISING;
  sConfig.IC1Selection = TIM_ICSELECTION_DIRECTTI;
  sConfig.IC1Prescaler = TIM_ICPSC_DIV1;
  sConfig.IC1Filter = 6;
  sConfig.IC2Polarity = TIM_ICPOLARITY_RISING;
  sConfig.IC2Selection = TIM_ICSELECTION_DIRECTTI;
  sConfig.IC2Prescaler = TIM_ICPSC_DIV1;
  sConfig.IC2Filter = 6;
  if (HAL_TIM_Encoder_Init(&htim8, &sConfig) != HAL_OK)
  {
    Error_Handler();
  }
  sMasterConfig.MasterOutputTrigger = TIM_TRGO_RESET;
  sMasterConfig.MasterOutputTrigger2 = TIM_TRGO2_RESET;
  sMasterConfig.MasterSlaveMode = TIM_MASTERSLAVEMODE_DISABLE;
  if (HAL_TIMEx_MasterConfigSynchronization(&htim8, &sMasterConfig) != HAL_OK)
  {
    Error_Handler();
  }
  /* USER CODE BEGIN TIM8_Init 2 */

  /* USER CODE END TIM8_Init 2 */

}

/**
  * @brief TIM12 Initialization Function
  * @param None
  * @retval None
  */
static void MX_TIM12_Init(void)
{

  /* USER CODE BEGIN TIM12_Init 0 */

  /* USER CODE END TIM12_Init 0 */

  TIM_ClockConfigTypeDef sClockSourceConfig = {0};
  TIM_MasterConfigTypeDef sMasterConfig = {0};
  TIM_OC_InitTypeDef sConfigOC = {0};

  /* USER CODE BEGIN TIM12_Init 1 */

  /* USER CODE END TIM12_Init 1 */
  htim12.Instance = TIM12;
  htim12.Init.Prescaler = 0;
  htim12.Init.CounterMode = TIM_COUNTERMODE_UP;
  htim12.Init.Period = 3199;
  htim12.Init.ClockDivision = TIM_CLOCKDIVISION_DIV1;
  htim12.Init.AutoReloadPreload = TIM_AUTORELOAD_PRELOAD_ENABLE;
  if (HAL_TIM_Base_Init(&htim12) != HAL_OK)
  {
    Error_Handler();
  }
  sClockSourceConfig.ClockSource = TIM_CLOCKSOURCE_INTERNAL;
  if (HAL_TIM_ConfigClockSource(&htim12, &sClockSourceConfig) != HAL_OK)
  {
    Error_Handler();
  }
  if (HAL_TIM_PWM_Init(&htim12) != HAL_OK)
  {
    Error_Handler();
  }
  sMasterConfig.MasterOutputTrigger = TIM_TRGO_RESET;
  sMasterConfig.MasterSlaveMode = TIM_MASTERSLAVEMODE_DISABLE;
  if (HAL_TIMEx_MasterConfigSynchronization(&htim12, &sMasterConfig) != HAL_OK)
  {
    Error_Handler();
  }
  sConfigOC.OCMode = TIM_OCMODE_PWM1;
  sConfigOC.Pulse = 0;
  sConfigOC.OCPolarity = TIM_OCPOLARITY_HIGH;
  sConfigOC.OCFastMode = TIM_OCFAST_DISABLE;
  if (HAL_TIM_PWM_ConfigChannel(&htim12, &sConfigOC, TIM_CHANNEL_2) != HAL_OK)
  {
    Error_Handler();
  }
  /* USER CODE BEGIN TIM12_Init 2 */

  /* USER CODE END TIM12_Init 2 */
  HAL_TIM_MspPostInit(&htim12);

}

/**
  * @brief TIM13 Initialization Function
  * @param None
  * @retval None
  */
static void MX_TIM13_Init(void)
{

  /* USER CODE BEGIN TIM13_Init 0 */

  /* USER CODE END TIM13_Init 0 */

  TIM_OC_InitTypeDef sConfigOC = {0};

  /* USER CODE BEGIN TIM13_Init 1 */

  /* USER CODE END TIM13_Init 1 */
  htim13.Instance = TIM13;
  htim13.Init.Prescaler = 0;
  htim13.Init.CounterMode = TIM_COUNTERMODE_UP;
  htim13.Init.Period = 3199;
  htim13.Init.ClockDivision = TIM_CLOCKDIVISION_DIV1;
  htim13.Init.AutoReloadPreload = TIM_AUTORELOAD_PRELOAD_ENABLE;
  if (HAL_TIM_Base_Init(&htim13) != HAL_OK)
  {
    Error_Handler();
  }
  if (HAL_TIM_PWM_Init(&htim13) != HAL_OK)
  {
    Error_Handler();
  }
  sConfigOC.OCMode = TIM_OCMODE_PWM1;
  sConfigOC.Pulse = 0;
  sConfigOC.OCPolarity = TIM_OCPOLARITY_HIGH;
  sConfigOC.OCFastMode = TIM_OCFAST_DISABLE;
  if (HAL_TIM_PWM_ConfigChannel(&htim13, &sConfigOC, TIM_CHANNEL_1) != HAL_OK)
  {
    Error_Handler();
  }
  /* USER CODE BEGIN TIM13_Init 2 */

  /* USER CODE END TIM13_Init 2 */
  HAL_TIM_MspPostInit(&htim13);

}

/**
  * @brief TIM14 Initialization Function
  * @param None
  * @retval None
  */
static void MX_TIM14_Init(void)
{

  /* USER CODE BEGIN TIM14_Init 0 */

  /* USER CODE END TIM14_Init 0 */

  TIM_OC_InitTypeDef sConfigOC = {0};

  /* USER CODE BEGIN TIM14_Init 1 */

  /* USER CODE END TIM14_Init 1 */
  htim14.Instance = TIM14;
  htim14.Init.Prescaler = 0;
  htim14.Init.CounterMode = TIM_COUNTERMODE_UP;
  htim14.Init.Period = 3199;
  htim14.Init.ClockDivision = TIM_CLOCKDIVISION_DIV1;
  htim14.Init.AutoReloadPreload = TIM_AUTORELOAD_PRELOAD_ENABLE;
  if (HAL_TIM_Base_Init(&htim14) != HAL_OK)
  {
    Error_Handler();
  }
  if (HAL_TIM_PWM_Init(&htim14) != HAL_OK)
  {
    Error_Handler();
  }
  sConfigOC.OCMode = TIM_OCMODE_PWM1;
  sConfigOC.Pulse = 0;
  sConfigOC.OCPolarity = TIM_OCPOLARITY_HIGH;
  sConfigOC.OCFastMode = TIM_OCFAST_DISABLE;
  if (HAL_TIM_PWM_ConfigChannel(&htim14, &sConfigOC, TIM_CHANNEL_1) != HAL_OK)
  {
    Error_Handler();
  }
  /* USER CODE BEGIN TIM14_Init 2 */

  /* USER CODE END TIM14_Init 2 */
  HAL_TIM_MspPostInit(&htim14);

}

/**
  * @brief TIM15 Initialization Function
  * @param None
  * @retval None
  */
static void MX_TIM15_Init(void)
{

  /* USER CODE BEGIN TIM15_Init 0 */

  /* USER CODE END TIM15_Init 0 */

  TIM_ClockConfigTypeDef sClockSourceConfig = {0};
  TIM_MasterConfigTypeDef sMasterConfig = {0};
  TIM_OC_InitTypeDef sConfigOC = {0};
  TIM_BreakDeadTimeConfigTypeDef sBreakDeadTimeConfig = {0};

  /* USER CODE BEGIN TIM15_Init 1 */

  /* USER CODE END TIM15_Init 1 */
  htim15.Instance = TIM15;
  htim15.Init.Prescaler = 0;
  htim15.Init.CounterMode = TIM_COUNTERMODE_UP;
  htim15.Init.Period = 3199;
  htim15.Init.ClockDivision = TIM_CLOCKDIVISION_DIV1;
  htim15.Init.RepetitionCounter = 0;
  htim15.Init.AutoReloadPreload = TIM_AUTORELOAD_PRELOAD_ENABLE;
  if (HAL_TIM_Base_Init(&htim15) != HAL_OK)
  {
    Error_Handler();
  }
  sClockSourceConfig.ClockSource = TIM_CLOCKSOURCE_INTERNAL;
  if (HAL_TIM_ConfigClockSource(&htim15, &sClockSourceConfig) != HAL_OK)
  {
    Error_Handler();
  }
  if (HAL_TIM_PWM_Init(&htim15) != HAL_OK)
  {
    Error_Handler();
  }
  sMasterConfig.MasterOutputTrigger = TIM_TRGO_RESET;
  sMasterConfig.MasterSlaveMode = TIM_MASTERSLAVEMODE_DISABLE;
  if (HAL_TIMEx_MasterConfigSynchronization(&htim15, &sMasterConfig) != HAL_OK)
  {
    Error_Handler();
  }
  sConfigOC.OCMode = TIM_OCMODE_PWM1;
  sConfigOC.Pulse = 0;
  sConfigOC.OCPolarity = TIM_OCPOLARITY_HIGH;
  sConfigOC.OCNPolarity = TIM_OCNPOLARITY_HIGH;
  sConfigOC.OCFastMode = TIM_OCFAST_DISABLE;
  sConfigOC.OCIdleState = TIM_OCIDLESTATE_RESET;
  sConfigOC.OCNIdleState = TIM_OCNIDLESTATE_RESET;
  if (HAL_TIM_PWM_ConfigChannel(&htim15, &sConfigOC, TIM_CHANNEL_1) != HAL_OK)
  {
    Error_Handler();
  }
  if (HAL_TIM_PWM_ConfigChannel(&htim15, &sConfigOC, TIM_CHANNEL_2) != HAL_OK)
  {
    Error_Handler();
  }
  sBreakDeadTimeConfig.OffStateRunMode = TIM_OSSR_DISABLE;
  sBreakDeadTimeConfig.OffStateIDLEMode = TIM_OSSI_DISABLE;
  sBreakDeadTimeConfig.LockLevel = TIM_LOCKLEVEL_OFF;
  sBreakDeadTimeConfig.DeadTime = 0;
  sBreakDeadTimeConfig.BreakState = TIM_BREAK_DISABLE;
  sBreakDeadTimeConfig.BreakPolarity = TIM_BREAKPOLARITY_HIGH;
  sBreakDeadTimeConfig.BreakFilter = 0;
  sBreakDeadTimeConfig.AutomaticOutput = TIM_AUTOMATICOUTPUT_DISABLE;
  if (HAL_TIMEx_ConfigBreakDeadTime(&htim15, &sBreakDeadTimeConfig) != HAL_OK)
  {
    Error_Handler();
  }
  /* USER CODE BEGIN TIM15_Init 2 */

  /* USER CODE END TIM15_Init 2 */
  HAL_TIM_MspPostInit(&htim15);

}

/**
  * @brief TIM16 Initialization Function
  * @param None
  * @retval None
  */
static void MX_TIM16_Init(void)
{

  /* USER CODE BEGIN TIM16_Init 0 */

  /* USER CODE END TIM16_Init 0 */

  TIM_OC_InitTypeDef sConfigOC = {0};
  TIM_BreakDeadTimeConfigTypeDef sBreakDeadTimeConfig = {0};

  /* USER CODE BEGIN TIM16_Init 1 */

  /* USER CODE END TIM16_Init 1 */
  htim16.Instance = TIM16;
  htim16.Init.Prescaler = 0;
  htim16.Init.CounterMode = TIM_COUNTERMODE_UP;
  htim16.Init.Period = 3199;
  htim16.Init.ClockDivision = TIM_CLOCKDIVISION_DIV1;
  htim16.Init.RepetitionCounter = 0;
  htim16.Init.AutoReloadPreload = TIM_AUTORELOAD_PRELOAD_ENABLE;
  if (HAL_TIM_Base_Init(&htim16) != HAL_OK)
  {
    Error_Handler();
  }
  if (HAL_TIM_PWM_Init(&htim16) != HAL_OK)
  {
    Error_Handler();
  }
  sConfigOC.OCMode = TIM_OCMODE_PWM1;
  sConfigOC.Pulse = 0;
  sConfigOC.OCPolarity = TIM_OCPOLARITY_HIGH;
  sConfigOC.OCNPolarity = TIM_OCNPOLARITY_HIGH;
  sConfigOC.OCFastMode = TIM_OCFAST_DISABLE;
  sConfigOC.OCIdleState = TIM_OCIDLESTATE_RESET;
  sConfigOC.OCNIdleState = TIM_OCNIDLESTATE_RESET;
  if (HAL_TIM_PWM_ConfigChannel(&htim16, &sConfigOC, TIM_CHANNEL_1) != HAL_OK)
  {
    Error_Handler();
  }
  sBreakDeadTimeConfig.OffStateRunMode = TIM_OSSR_DISABLE;
  sBreakDeadTimeConfig.OffStateIDLEMode = TIM_OSSI_DISABLE;
  sBreakDeadTimeConfig.LockLevel = TIM_LOCKLEVEL_OFF;
  sBreakDeadTimeConfig.DeadTime = 0;
  sBreakDeadTimeConfig.BreakState = TIM_BREAK_DISABLE;
  sBreakDeadTimeConfig.BreakPolarity = TIM_BREAKPOLARITY_HIGH;
  sBreakDeadTimeConfig.BreakFilter = 0;
  sBreakDeadTimeConfig.AutomaticOutput = TIM_AUTOMATICOUTPUT_DISABLE;
  if (HAL_TIMEx_ConfigBreakDeadTime(&htim16, &sBreakDeadTimeConfig) != HAL_OK)
  {
    Error_Handler();
  }
  /* USER CODE BEGIN TIM16_Init 2 */

  /* USER CODE END TIM16_Init 2 */
  HAL_TIM_MspPostInit(&htim16);

}

/**
  * @brief GPIO Initialization Function
  * @param None
  * @retval None
  */
static void MX_GPIO_Init(void)
{
  GPIO_InitTypeDef GPIO_InitStruct = {0};
  /* USER CODE BEGIN MX_GPIO_Init_1 */

  /* USER CODE END MX_GPIO_Init_1 */

  /* GPIO Ports Clock Enable */
  __HAL_RCC_GPIOE_CLK_ENABLE();
  __HAL_RCC_GPIOF_CLK_ENABLE();
  __HAL_RCC_GPIOA_CLK_ENABLE();
  __HAL_RCC_GPIOB_CLK_ENABLE();
  __HAL_RCC_GPIOD_CLK_ENABLE();
  __HAL_RCC_GPIOC_CLK_ENABLE();

  /*Configure GPIO pin Output Level */
  HAL_GPIO_WritePin(GPIOE, M1_A_Pin|M2_A_Pin|M1_B_Pin|M6_A_Pin
                          |M6_B_Pin, GPIO_PIN_RESET);

  /*Configure GPIO pin Output Level */
  HAL_GPIO_WritePin(M2_B_GPIO_Port, M2_B_Pin, GPIO_PIN_RESET);

  /*Configure GPIO pin Output Level */
  HAL_GPIO_WritePin(GPIOD, M5_A_Pin|M5_B_Pin|M3_A_Pin|M3_B_Pin
                          |M4_A_Pin|M4_B_Pin, GPIO_PIN_RESET);

  /*Configure GPIO pins : M1_A_Pin M2_A_Pin M1_B_Pin M6_A_Pin
                           M6_B_Pin */
  GPIO_InitStruct.Pin = M1_A_Pin|M2_A_Pin|M1_B_Pin|M6_A_Pin
                          |M6_B_Pin;
  GPIO_InitStruct.Mode = GPIO_MODE_OUTPUT_PP;
  GPIO_InitStruct.Pull = GPIO_NOPULL;
  GPIO_InitStruct.Speed = GPIO_SPEED_FREQ_LOW;
  HAL_GPIO_Init(GPIOE, &GPIO_InitStruct);

  /*Configure GPIO pin : M2_B_Pin */
  GPIO_InitStruct.Pin = M2_B_Pin;
  GPIO_InitStruct.Mode = GPIO_MODE_OUTPUT_PP;
  GPIO_InitStruct.Pull = GPIO_NOPULL;
  GPIO_InitStruct.Speed = GPIO_SPEED_FREQ_LOW;
  HAL_GPIO_Init(M2_B_GPIO_Port, &GPIO_InitStruct);

  /*Configure GPIO pins : PA8 PA11 PA12 */
  GPIO_InitStruct.Pin = GPIO_PIN_8|GPIO_PIN_11|GPIO_PIN_12;
  GPIO_InitStruct.Mode = GPIO_MODE_AF_PP;
  GPIO_InitStruct.Pull = GPIO_NOPULL;
  GPIO_InitStruct.Speed = GPIO_SPEED_FREQ_LOW;
  GPIO_InitStruct.Alternate = GPIO_AF10_OTG1_FS;
  HAL_GPIO_Init(GPIOA, &GPIO_InitStruct);

  /*Configure GPIO pins : M5_A_Pin M5_B_Pin M3_A_Pin M3_B_Pin
                           M4_A_Pin M4_B_Pin */
  GPIO_InitStruct.Pin = M5_A_Pin|M5_B_Pin|M3_A_Pin|M3_B_Pin
                          |M4_A_Pin|M4_B_Pin;
  GPIO_InitStruct.Mode = GPIO_MODE_OUTPUT_PP;
  GPIO_InitStruct.Pull = GPIO_NOPULL;
  GPIO_InitStruct.Speed = GPIO_SPEED_FREQ_LOW;
  HAL_GPIO_Init(GPIOD, &GPIO_InitStruct);

  /* USER CODE BEGIN MX_GPIO_Init_2 */

  /* USER CODE END MX_GPIO_Init_2 */
}

/* USER CODE BEGIN 4 */
void BSP_PB_Callback(Button_TypeDef Button)
{
    if (Button == BUTTON_USER)
    {
        button_event = 1U;
    }
}

void HAL_FDCAN_RxFifo0Callback(FDCAN_HandleTypeDef *hfdcan,uint32_t RxFifo0ITs){
	FDCAN_RxHeaderTypeDef rxHeader;  // Storage for CAN header
	uint8_t rxData[8];              // Storage for  CAN data
	if (hfdcan == &hfdcan1 &&
	        (RxFifo0ITs & FDCAN_IT_RX_FIFO0_NEW_MESSAGE) != 0U){

		while(HAL_FDCAN_GetRxFifoFillLevel(hfdcan, FDCAN_RX_FIFO0)>0U){
			if (HAL_FDCAN_GetRxMessage(hfdcan, FDCAN_RX_FIFO0,&rxHeader, rxData) != HAL_OK){break;}
			if (rxHeader.Identifier == 0U){
				can_command = STOP;
				command_flag = true;
			}

			else if(rxHeader.Identifier == 1U){
				can_command = GO;
				command_flag = true;
			}
		}
	}
}

/* USER CODE END 4 */

/**
  * @brief  This function is executed in case of error occurrence.
  * @retval None
  */
void Error_Handler(void)
{
  /* USER CODE BEGIN Error_Handler_Debug */
  /* User can add his own implementation to report the HAL error return state */
  __disable_irq();
  while (1)
  {
  }
  /* USER CODE END Error_Handler_Debug */
}
#ifdef USE_FULL_ASSERT
/**
  * @brief  Reports the name of the source file and the source line number
  *         where the assert_param error has occurred.
  * @param  file: pointer to the source file name
  * @param  line: assert_param error line source number
  * @retval None
  */
void assert_failed(uint8_t *file, uint32_t line)
{
  /* USER CODE BEGIN 6 */
  /* User can add his own implementation to report the file name and line number,
     ex: printf("Wrong parameters value: file %s on line %d\r\n", file, line) */
  /* USER CODE END 6 */
}
#endif /* USE_FULL_ASSERT */
