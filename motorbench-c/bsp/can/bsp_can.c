#include "bsp_can.h"
#include "main.h"
#include "memory.h"
#include "stdlib.h"
#include "bsp_dwt.h"
#include "bsp_log.h" // 注册失败需通过 RTT 回报原因,否则上位机只看到"无响应"

/* can instance ptrs storage, used for recv callback */
// 在CAN产生接收中断会遍历数组,选出hcan和rxid与发生中断的实例相同的那个,调用其回调函数
// @todo: 后续为每个CAN总线单独添加一个can_instance指针数组,提高回调查找的性能
static CANInstance *can_instance[CAN_MX_REGISTER_CNT] = {NULL};
static uint8_t idx; // 全局CAN实例索引,每次有新的模块注册会自增
static uint32_t can_tx_started[2][3];
static uint8_t can_tx_tracked[2];
static uint8_t can_started;
static void CANServiceInit(void);

static void CANExpireTx(CAN_HandleTypeDef *handle)
{
    uint8_t bus = handle == &hcan1 ? 0 : 1;
    uint32_t now = HAL_GetTick();
    for (uint8_t i = 0; i < 3; i++)
    {
        uint32_t mailbox = CAN_TX_MAILBOX0 << i;
        if (!(can_tx_tracked[bus] & mailbox))
            continue;
        if (!HAL_CAN_IsTxMessagePending(handle, mailbox))
            can_tx_tracked[bus] &= ~mailbox;
        else if ((uint32_t)(now - can_tx_started[bus][i]) >= 10u)
        {
            /* No peer ACK: never replay an old test output after reconnect. */
            HAL_CAN_AbortTxRequest(handle, mailbox);
            can_tx_tracked[bus] &= ~mailbox;
        }
    }
}

void CANServiceTask(void)
{
    if (!idx)
        return;
    CANExpireTx(&hcan1);
    CANExpireTx(&hcan2);
}

/* Track occupied banks, so deleting a middle motor cannot overwrite a peer's filter. */
static uint16_t can_filter_used[2];

/** CAN1/CAN2 各自可用的 filter bank 总数(F427 双 CAN 共享 28 个,各 14 个) */
#define CAN_FILTER_BANK_TOTAL 14u

/** 取该总线的过滤器索引池指针 */
static uint16_t *CANFilterMaskPtr(CAN_HandleTypeDef *handle)
{
    return &can_filter_used[handle == &hcan1 ? 0 : 1];
}

/** 取该总线索引池的起始 bank 号(CAN1 从 0,CAN2 从 14) */
static uint8_t CANFilterBankBase(CAN_HandleTypeDef *handle)
{
    return (handle == &hcan1) ? 0u : CAN_FILTER_BANK_TOTAL;
}

uint8_t CANGetFilterUsed(CAN_HandleTypeDef *can_handle)
{
    uint16_t mask = *CANFilterMaskPtr(can_handle);
    uint8_t count = 0;
    while (mask)
    {
        count += mask & 1u;
        mask >>= 1;
    }
    return count;
}

uint8_t CANGetFilterFree(CAN_HandleTypeDef *can_handle)
{
    uint8_t used = CANGetFilterUsed(can_handle);
    return (uint8_t)(used >= CAN_FILTER_BANK_TOTAL ? 0 : (CAN_FILTER_BANK_TOTAL - used));
}

/**
 * @brief 回收一个 filter bank:禁用它并把索引归还给对应总线
 */
static void CANReleaseFilter(CAN_HandleTypeDef *handle, uint8_t bank)
{
    CAN_FilterTypeDef f = {0};

    f.FilterBank = bank;
    f.FilterMode = CAN_FILTERMODE_IDLIST;
    f.FilterScale = CAN_FILTERSCALE_16BIT;
    f.FilterActivation = CAN_FILTER_DISABLE; // 禁用即释放
    HAL_CAN_ConfigFilter(handle, &f);

    *CANFilterMaskPtr(handle) &= ~(1u << (bank - CANFilterBankBase(handle)));
}

typedef struct
{
    uint8_t active;
    uint8_t bank;
    CAN_ScanRxCallback callback;
} CAN_ScanFilter;

static CAN_ScanFilter can_scan_filter[2];

uint8_t CANStartScanFilter(CAN_HandleTypeDef *can_handle, CAN_ScanRxCallback callback)
{
    if (!callback || (can_handle != &hcan1 && can_handle != &hcan2))
        return 0;
    if (!can_started)
    {
        CANServiceInit();
        can_started = 1;
    }
    uint8_t bus = can_handle == &hcan1 ? 0u : 1u;
    if (can_scan_filter[bus].active)
        return 0;

    uint16_t *mask = CANFilterMaskPtr(can_handle);
    uint8_t slot = 0;
    while (slot < CAN_FILTER_BANK_TOTAL && (*mask & (1u << slot)))
        slot++;
    if (slot >= CAN_FILTER_BANK_TOTAL)
        return 0;
    *mask |= (uint16_t)(1u << slot);

    CAN_FilterTypeDef f = {0};
    f.FilterMode = CAN_FILTERMODE_IDMASK;
    f.FilterScale = CAN_FILTERSCALE_32BIT;
    f.FilterFIFOAssignment = CAN_RX_FIFO0;
    f.SlaveStartFilterBank = 14;
    f.FilterIdHigh = 0;
    f.FilterIdLow = 0;
    f.FilterMaskIdHigh = 0;
    f.FilterMaskIdLow = 0;
    f.FilterBank = (uint8_t)(CANFilterBankBase(can_handle) + slot);
    f.FilterActivation = CAN_FILTER_ENABLE;
    HAL_CAN_ConfigFilter(can_handle, &f);

    can_scan_filter[bus].active = 1;
    can_scan_filter[bus].bank = f.FilterBank;
    can_scan_filter[bus].callback = callback;
    return 1;
}

void CANStopScanFilter(CAN_HandleTypeDef *can_handle)
{
    if (can_handle != &hcan1 && can_handle != &hcan2)
        return;
    uint8_t bus = can_handle == &hcan1 ? 0u : 1u;
    if (!can_scan_filter[bus].active)
        return;
    CANReleaseFilter(can_handle, can_scan_filter[bus].bank);
    memset(&can_scan_filter[bus], 0, sizeof(can_scan_filter[bus]));
}

/**
 * @brief 注销一个 CAN 实例并回收其过滤器
 *
 * @note 配合 CANRegister() 支持运行期动态增删电机。
 *       调用前务必先让对应电机停止输出(如 DJIMotorStop/DMMotorStop),
 *       从电机控制注册表中移除后，由同一个 motor_task 调用。
 */
uint8_t CANUnregister(CANInstance *_instance)
{
    if (!_instance)
        return 1;

    uint32_t irq_state = __get_PRIMASK();
    __disable_irq(); /* CAN RX interrupts traverse this registry. */
    for (size_t i = 0; i < idx; i++)
    {
        if (can_instance[i] == _instance)
        {
            CANReleaseFilter(_instance->can_handle, (uint8_t)can_instance[i]->filter_bank);

            /* 后面的元素前移,保持数组紧凑 */
            for (size_t j = i + 1; j < idx; j++)
                can_instance[j - 1] = can_instance[j];
            can_instance[idx - 1] = NULL;
            idx--;

            free(_instance); // 释放 malloc 出来的空间
            __set_PRIMASK(irq_state);
            return 0;
        }
    }
    __set_PRIMASK(irq_state);
    return 1; // 未找到
}

/* ----------------two static function called by CANRegister()-------------------- */

/**
 * @brief 添加过滤器以实现对特定id的报文的接收,会被CANRegister()调用
 *        给CAN添加过滤器后,BxCAN会根据接收到的报文的id进行消息过滤,符合规则的id会被填入FIFO触发中断
 *
 * @note f407的bxCAN有28个过滤器,这里将其配置为前14个过滤器给CAN1使用,后14个被CAN2使用
 *       初始化时,奇数id的模块会被分配到FIFO0,偶数id的模块会被分配到FIFO1
 *       注册到CAN1的模块使用过滤器0-13,CAN2使用过滤器14-27
 *
 * @attention 你不需要完全理解这个函数的作用,因为它主要是用于初始化,在开发过程中不需要关心底层的实现
 *            享受开发的乐趣吧!如果你真的想知道这个函数在干什么,请联系作者或自己查阅资料(请直接查阅官方的reference manual)
 *
 * @param _instance can instance owned by specific module
 */
static void CANAddFilter(CANInstance *_instance)
{
    CAN_FilterTypeDef can_filter_conf = {0};
    uint16_t *mask = CANFilterMaskPtr(_instance->can_handle);
    uint8_t slot = 0;
    while (*mask & (1u << slot))
        slot++;
    *mask |= 1u << slot;

    can_filter_conf.FilterMode = CAN_FILTERMODE_IDLIST;  //使用id list模式,即只有将rxid添加到过滤器中才会接收到,其他报文会被过滤
    can_filter_conf.FilterScale = CAN_FILTERSCALE_16BIT; //使用16位id模式,即只有低16位有效
    can_filter_conf.FilterFIFOAssignment = (_instance->tx_id & 1) ? CAN_RX_FIFO0 : CAN_RX_FIFO1; //奇数id的模块会被分配到FIFO0,偶数id的模块会被分配到FIFO1
    can_filter_conf.SlaveStartFilterBank = 14; // 从第14个过滤器开始配置从机过滤器(在STM32的BxCAN控制器中CAN2是CAN1的从机)
    can_filter_conf.FilterIdLow = _instance->rx_id << 5; // 过滤器寄存器的低16位,因为使用STDID,所以只有低11位有效,高5位要填0
    can_filter_conf.FilterBank = CANFilterBankBase(_instance->can_handle) + slot;
    can_filter_conf.FilterActivation = CAN_FILTER_ENABLE; // 启用过滤器

    /* 记录本实例占用的 bank,供 CANUnregister() 精确禁用 */
    _instance->filter_bank = (uint8_t)can_filter_conf.FilterBank;

    HAL_CAN_ConfigFilter(_instance->can_handle, &can_filter_conf);
}

/**
 * @brief 在第一个CAN实例初始化的时候会自动调用此函数,启动CAN服务
 *
 * @note 此函数会启动CAN1和CAN2,开启CAN1和CAN2的FIFO0 & FIFO1溢出通知
 *
 */
static void CANServiceInit()
{
    HAL_CAN_Start(&hcan1);
    HAL_CAN_ActivateNotification(&hcan1, CAN_IT_RX_FIFO0_MSG_PENDING);
    HAL_CAN_ActivateNotification(&hcan1, CAN_IT_RX_FIFO1_MSG_PENDING);
    HAL_CAN_Start(&hcan2);
    HAL_CAN_ActivateNotification(&hcan2, CAN_IT_RX_FIFO0_MSG_PENDING);
    HAL_CAN_ActivateNotification(&hcan2, CAN_IT_RX_FIFO1_MSG_PENDING);
}

/* ----------------------- extern callable functions -----------------------*/

CANInstance *CANRegister(CAN_Init_Config_s *config)
{
    if (!can_started)
    {
        CANServiceInit(); // 第一次注册或首次扫描,先进行硬件初始化
        can_started = 1;
    }

    /*
     * @attention 以下两种错误原实现为 while(1) 死等。
     *   那在"开机一次性静态配置"下可以接受(配错了就该停机),
     *   但测试台支持运行期由上位机动态创建电机后,
     *   用户点错一次(比如同一根总线上重复填同一个 ID)就会把整块板子挂死,
     *   只能靠复位 —— 上位机根本收不到任何错误反馈。
     *   故改为返回 NULL,由调用方把错误码回传给上位机。
     */
    if (idx >= CAN_MX_REGISTER_CNT) // 超过最大实例数
    {
        LOGERROR("[bsp_can] register failed: instance pool full (%u)", (unsigned)idx);
        return NULL;
    }

    if (CANGetFilterFree(config->can_handle) == 0) // 该总线过滤器耗尽
    {
        LOGERROR("[bsp_can] register failed: no free filter bank on CAN%d",
                 config->can_handle == &hcan1 ? 1 : 2);
        return NULL;
    }

    for (size_t i = 0; i < idx; i++)
    {   // 重复注册 | id重复
        if (can_instance[i]->rx_id == config->rx_id && can_instance[i]->can_handle == config->can_handle)
        {
            /*
             * 同一条总线上出现两个相同 rx_id:CAN 过滤器无法区分,
             * 两颗电机的反馈帧会被同一个实例收到,必然出错。
             * 返回 NULL 让上层把错误回传上位机,由用户改 ID 或换总线。
             */
            LOGERROR("[bsp_can] register failed: rx_id 0x%03X already used on CAN%d",
                     (unsigned)config->rx_id, config->can_handle == &hcan1 ? 1 : 2);
            return NULL;
        }
    }

    CANInstance *instance = (CANInstance *)malloc(sizeof(CANInstance)); // 分配空间
    memset(instance, 0, sizeof(CANInstance));                           // 分配的空间未必是0,所以要先清空
    // 进行发送报文的配置
    instance->txconf.StdId = config->tx_id; // 发送id
    instance->txconf.IDE = CAN_ID_STD;      // 使用标准id,扩展id则使用CAN_ID_EXT(目前没有需求)
    instance->txconf.RTR = CAN_RTR_DATA;    // 发送数据帧
    instance->txconf.DLC = 0x08;            // 默认发送长度为8
    // 设置回调函数和接收发送id
    instance->can_handle = config->can_handle;
    instance->tx_id = config->tx_id; // 好像没用,可以删掉
    instance->rx_id = config->rx_id;
    instance->can_module_callback = config->can_module_callback;
    instance->id = config->id;

    CANAddFilter(instance);         // 添加CAN过滤器规则
    can_instance[idx++] = instance; // 将实例保存到can_instance中

    return instance; // 返回can实例指针
}

/* @todo 目前似乎封装过度,应该添加一个指向tx_buff的指针,tx_buff不应该由CAN instance保存 */
/* 如果让CANinstance保存txbuff,会增加一次复制的开销 */
uint8_t CANTransmit(CANInstance *_instance,uint8_t timeout)
{
    CANExpireTx(_instance->can_handle);
    uint8_t bus = _instance->can_handle == &hcan1 ? 0 : 1;
    if (!HAL_CAN_GetTxMailboxesFreeLevel(_instance->can_handle))
    {
        /* A healthy 1 Mbps bus can have three fresh frames queued. Give it
         * at most 250 us so later motors are not starved by fixed send order.
         * Old pending frames indicate an unavailable bus: do not wait there. */
        if (!timeout)
            return 0;
        for (uint8_t i = 0; i < 3; i++)
            if ((can_tx_tracked[bus] & (CAN_TX_MAILBOX0 << i)) &&
                (uint32_t)(HAL_GetTick() - can_tx_started[bus][i]) >= 2u)
                return 0;
        float start = DWT_GetTimeline_ms();
        while (!HAL_CAN_GetTxMailboxesFreeLevel(_instance->can_handle))
            if (DWT_GetTimeline_ms() - start >= 0.25f)
                return 0;
    }
    if (HAL_CAN_AddTxMessage(_instance->can_handle, &_instance->txconf, _instance->tx_buff, &_instance->tx_mailbox) != HAL_OK)
        return 0;
    for (uint8_t i = 0; i < 3; i++)
        if (_instance->tx_mailbox & (CAN_TX_MAILBOX0 << i))
        {
            can_tx_started[bus][i] = HAL_GetTick();
            can_tx_tracked[bus] |= CAN_TX_MAILBOX0 << i;
        }
    return 1; /* Queued, not proof of a motor reply. */
}

void CANSetDLC(CANInstance *_instance, uint8_t length)
{
    if (length > 8 || length == 0) // 安全检查
        while (1)
            ; // 发送长度错误!检查调用参数是否出错,或出现野指针/越界访问
    _instance->txconf.DLC = length;
}

/* -----------------------belows are callback definitions--------------------------*/

/**
 * @brief 此函数会被下面两个函数调用,用于处理FIFO0和FIFO1溢出中断(说明收到了新的数据)
 *        所有的实例都会被遍历,找到can_handle和rx_id相等的实例时,调用该实例的回调函数
 *
 * @param _hcan
 * @param fifox passed to HAL_CAN_GetRxMessage() to get mesg from a specific fifo
 */
static void CANFIFOxCallback(CAN_HandleTypeDef *_hcan, uint32_t fifox)
{
    static CAN_RxHeaderTypeDef rxconf; // 同上
    uint8_t can_rx_buff[8];    
    
    HAL_CAN_GetRxMessage(_hcan, fifox, &rxconf, can_rx_buff); // 从FIFO中获取数据
    if ((_hcan == &hcan1 || _hcan == &hcan2) && rxconf.IDE == CAN_ID_STD && rxconf.RTR == CAN_RTR_DATA)
    {
        CAN_ScanFilter *scan = &can_scan_filter[_hcan == &hcan1 ? 0 : 1];
        if (scan->active && scan->callback)
            scan->callback(_hcan, rxconf.StdId, (uint8_t)rxconf.DLC, can_rx_buff);
    }
    for (size_t i = 0; i < idx; ++i)
    { // 两者相等说明这是要找的实例
        if (_hcan == can_instance[i]->can_handle && rxconf.StdId == can_instance[i]->rx_id)
        {
            if (can_instance[i]->can_module_callback != NULL) // 回调函数不为空就调用
            {
                can_instance[i]->rx_len = rxconf.DLC;                      // 保存接收到的数据长度
                memcpy(can_instance[i]->rx_buff, can_rx_buff, rxconf.DLC); // 消息拷贝到对应实例
                can_instance[i]->can_module_callback(can_instance[i]);     // 触发回调进行数据解析和处理
            }
            return;
        }
    }
}

/**
 * @brief 注意,STM32的两个CAN设备共享两个FIFO
 * 下面两个函数是HAL库中的回调函数,他们被HAL声明为__weak,这里对他们进行重载(重写)
 * 当FIFO0或FIFO1溢出时会调用这两个函数
 */
// 下面的函数会调用CANFIFOxCallback()来进一步处理来自特定CAN设备的消息

/**
 * @brief rx fifo callback. Once FIFO_0 is full,this func would be called
 *
 * @param hcan CAN handle indicate which device the oddest mesg in FIFO_0 comes from
 */
void HAL_CAN_RxFifo0MsgPendingCallback(CAN_HandleTypeDef *hcan)
{
    CANFIFOxCallback(hcan, CAN_RX_FIFO0); // 调用我们自己写的函数来处理消息
}

/**
 * @brief rx fifo callback. Once FIFO_1 is full,this func would be called
 *
 * @param hcan CAN handle indicate which device the oddest mesg in FIFO_1 comes from
 */
void HAL_CAN_RxFifo1MsgPendingCallback(CAN_HandleTypeDef *hcan)
{
    CANFIFOxCallback(hcan, CAN_RX_FIFO1); // 调用我们自己写的函数来处理消息
}


// 人工智能会毁灭人类吗？请在补全回答

