/*
 * 本软件采用 GPLv3 和商业许可证双重授权
 * 有关完整的许可证信息，请参阅随软件分发的 LICENSE.md 文件
 */

#include <stdio.h>      // 标准输入输出库
#include <stdlib.h>     // 标准库函数
#include <string.h>     // 字符串处理库
#include <inttypes.h>   // 整数类型格式化宏

#include "soem/soem.h"  // SOEM (Simple Open EtherCAT Master) 主头文件

/** 监控超时时间（微秒），用于从站状态监控 */
#define EC_TIMEOUTMON 500

/** PO2SOconfig 回调：演示在 PRE-OP → SAFE-OP 之间动态修改 PDO 映射
 *
 * 行为：在默认 TxPDO 末尾追加一项 0x6077 Torque Actual Value (INT16, 16 bit)
 *       仅作为"无关紧要"的只读数据用于验证回调被成功调用。
 *
 * 调用时机：由 SOEM 在 ecx_config_map_group → ecx_map_coe_soe 内自动调用，
 *           此时从站处于 PRE-OP 状态，可通过 SDO 修改对象字典。
 *
 * 验证方式：
 *   1) 看终端是否打印 ">>> [PO2SOconfig] Slave N ..." 日志
 *   2) 调用结束后，SOEM 会重新读 PDO 映射，SM3 (输入) 长度应由 19 → 21 字节
 *      （即 group->Ibytes 比修改前多 2）
 */
static int my_po2so_config(ecx_contextt *context, uint16 slave)
{
   int wk = 0;
   uint8 zero8 = 0;
   uint8 cnt = 0;
   int sz;
   uint16 txpdo_idx = 0;
   /* 编码格式 0xIIIISSLL：0x6077 子索引 0x00 长度 0x10 (16 bit) */
   uint32 new_entry = 0x60770010;

   printf(">>> [PO2SOconfig] Slave %d 进入回调，准备追加 TxPDO 项\n", slave);

   /* 1) 读 0x1C13:01 找到当前 TxPDO 映射对象索引 (通常是 0x1A00) 
   一般1A00对应一种模式；1A01对应一种模式；而1A00：0N则对应有多少条PDO信息
   */
   sz = sizeof(txpdo_idx);
   wk = ecx_SDOread(context, slave, 0x1C13, 0x01, FALSE, &sz, &txpdo_idx, EC_TIMEOUTRXM);
   if (wk <= 0 || txpdo_idx == 0)
   {
      printf("    Slave %d: 读 0x1C13:01 失败 (wkc=%d)，跳过修改\n", slave, wk);
      return 0;
   }
   printf("    Slave %d: 当前 TxPDO 映射对象 = 0x%04X\n", slave, txpdo_idx);

   /* 2) 读该映射对象 :00，得到当前条目数 */
   sz = sizeof(cnt);
   wk = ecx_SDOread(context, slave, txpdo_idx, 0x00, FALSE, &sz, &cnt, EC_TIMEOUTRXM);
   if (wk <= 0)
   {
      printf("    Slave %d: 读 0x%04X:00 失败\n", slave, txpdo_idx);
      return 0;
   }
   printf("    Slave %d: 0x%04X 当前条目数 = %u，将追加为第 %u 项\n",
          slave, txpdo_idx, cnt, cnt + 1);

   /* 3) :00 = 0 解锁子索引列表 (CiA 事务模型) */
   wk = ecx_SDOwrite(context, slave, txpdo_idx, 0x00, FALSE,
                     sizeof(zero8), &zero8, EC_TIMEOUTRXM);
   if (wk <= 0)
   {
      printf("    Slave %d: 清零 0x%04X:00 失败\n", slave, txpdo_idx);
      return 0;
   }

   /* 4) 写入新的子索引条目 :(cnt+1) = 0x60770010 */
   wk = ecx_SDOwrite(context, slave, txpdo_idx, (uint8)(cnt + 1), FALSE,
                     sizeof(new_entry), &new_entry, EC_TIMEOUTRXM);
   if (wk <= 0)
   {
      printf("    Slave %d: 写 0x%04X:%02X 失败，回滚\n",
             slave, txpdo_idx, cnt + 1);
      /* 失败时把 :00 改回原值，避免从站映射不一致 */
      (void)ecx_SDOwrite(context, slave, txpdo_idx, 0x00, FALSE,
                         sizeof(cnt), &cnt, EC_TIMEOUTRXM);
      return 0;
   }

   /* 5) :00 = cnt+1 提交事务 */
   cnt = (uint8)(cnt + 1);
   wk = ecx_SDOwrite(context, slave, txpdo_idx, 0x00, FALSE,
                     sizeof(cnt), &cnt, EC_TIMEOUTRXM);
   if (wk <= 0)
   {
      printf("    Slave %d: 提交 0x%04X:00 = %u 失败\n", slave, txpdo_idx, cnt);
      return 0;
   }

   printf("<<< [PO2SOconfig] Slave %d 完成，TxPDO 末尾已追加 0x6077 "
          "Torque Actual Value (INT16, 16bit)，新条目数 = %u\n", slave, cnt);
   return 1;
}

/** 每秒的纳秒数，用于时间计算 */
#define NSEC_PER_SEC  1000000000

/** IOmap 缓冲区，用于存储过程数据的输入输出映射 */
static uint8 IOmap[4096];
/** 实时线程句柄，用于 EtherCAT 过程数据交换 */
static OSAL_THREAD_HANDLE threadrt;
/** 错误检查线程句柄，用于从站错误处理 */
static OSAL_THREAD_HANDLE thread1;
/** 预期的工作计数器（Working Counter），用于验证数据交换是否成功 */
static int expectedWKC;
/** 实际的工作计数器 */
static int wkc;
/** 映射完成标志，表示 PDO 映射已完成 */
static int mappingdone;
/** 运行标志，控制实时线程是否执行数据交换 */
static int dorun;
/** 运行状态标志，表示是否处于 OPERATIONAL 状态 */
static int inOP;
/** 工作计数器检查计数器，用于检测连续的 WKC 错误 */
static int dowkccheck;
/** 当前从站组编号 */
static int currentgroup = 0;
/** 循环计数器，记录数据交换的周期数 */
static int cycle = 0;
/** 周期时间（纳秒），默认为 1ms */
static int64_t cycletime = 1000000;

/** EtherCAT 上下文结构体，包含所有 EtherCAT 主站的状态信息 */
static ecx_contextt ctx;

/** 向 ec_timet 时间结构体添加纳秒
 * @param ts 指向时间结构体的指针
 * @param addtime 要添加的时间（纳秒）
 * 
 * 功能：
 * - 将纳秒值转换为秒和纳秒的组合
 * - 将转换后的时间加到目标时间结构体上
 */
void add_time_ns(ec_timet *ts, int64 addtime)
{
   ec_timet addts; // 临时时间结构体

   // 计算纳秒部分（取模）
   addts.tv_nsec = addtime % NSEC_PER_SEC;
   // 计算秒部分（除法）
   addts.tv_sec = (addtime - addts.tv_nsec) / NSEC_PER_SEC;
   // 将临时时间加到目标时间上
   osal_timespecadd(ts, &addts, ts);
}

/** PI 控制器的比例增益，用于时间同步 */
static float pgain = 0.01f;
/** PI 控制器的积分增益，用于时间同步 */
static float igain = 0.00002f;
/** 同步偏移量，设置 Linux 同步点比 DC 同步点晚 500us（示例值） */
static int64 syncoffset = 500000;
/** 时间误差，记录当前的时间偏差 */
static int64 timeerror;

/** PI 控制器计算，使 Linux 时间与 DC（分布式时钟）时间同步
 * @param reftime 参考时间（DC 时间）
 * @param cycletime 周期时间（纳秒）
 * @param offsettime 输出参数，计算出的时间偏移量
 * 
 * 功能：
 * - 使用 PI（比例-积分）控制算法计算时间偏移
 * - 使 Linux 系统时间与 EtherCAT 从站的 DC 时间同步
 * - 用于实现精确的周期性数据交换
 */
void ec_sync(int64 reftime, int64 cycletime, int64 *offsettime)
{
   static int64 integral = 0; // 积分项，累积时间误差
   int64 delta; // 时间差
   
   // 计算相对于周期的时间差
   delta = (reftime - syncoffset) % cycletime;
   // 如果时间差超过半个周期，进行修正（处理周期边界）
   if (delta > (cycletime / 2))
   {
      delta = delta - cycletime;
   }
   // 计算时间误差（取负值）
   timeerror = -delta;
   // 累积误差到积分项
   integral += timeerror;
   // PI 控制器输出：比例项 + 积分项
   *offsettime = (int64)((timeerror * pgain) + (integral * igain));
}

/** 周期性实时 EtherCAT 线程
 * 这是主站的核心线程，负责周期性地发送和接收过程数据
 * 
 * 功能：
 * - 等待 PDO 映射完成
 * - 初始化时间同步
 * - 周期性地发送过程数据到从站
 * - 接收从站的过程数据
 * - 检查工作计数器（WKC）
 * - 如果支持 DC，进行时间同步
 * - 处理邮箱数据
 */
OSAL_THREAD_FUNC_RT ecatthread(void)
{
   ec_timet ts; // 时间结构体，用于周期控制
   int ht; // 毫秒时间，用于时间对齐
   static int64_t toff = 0; // 时间偏移量，用于 DC 同步

   dorun = 0; // 初始状态设置为不运行
   // 等待 PDO 映射完成
   while (!mappingdone)
   {
      osal_usleep(100); // 每 100ms 检查一次
   }
   // 获取单调时间（系统启动时间）
   osal_get_monotonic_time(&ts);
   // 将时间对齐到下一个毫秒边界
   ht = (ts.tv_nsec / 1000000) + 1; /* 四舍五入到最近的毫秒 */
   ts.tv_nsec = ht * 1000000; // 设置纳秒部分
   // 发送初始过程数据
   ecx_send_processdata(&ctx);
   // 主循环：周期性数据交换
   while (1)
   {
      /* 计算下一个周期的开始时间 */
      add_time_ns(&ts, cycletime + toff);
      /* 等待到周期开始时间 */
      osal_monotonic_sleep(&ts);
      // 如果允许运行
      if (dorun > 0)
      {
         cycle++; // 增加周期计数器
         // 接收过程数据，使用默认超时时间
         wkc = ecx_receive_processdata(&ctx, EC_TIMEOUTRET);
         // 检查工作计数器是否匹配预期值
         if (wkc != expectedWKC)
            dowkccheck++; // 不匹配则增加错误计数
         else
            dowkccheck = 0; // 匹配则清除错误计数

         // 如果网络支持分布式时钟（DC）且数据交换成功
         if (ctx.slavelist[0].hasdc && (wkc > 0))
         {
            /* 计算时间偏移量，使 Linux 时间与 DC 时间同步 */
            ec_sync(ctx.DCtime, cycletime, &toff);
         }
         // 处理邮箱数据（最多处理 4 个）
         ecx_mbxhandler(&ctx, 0, 4);
         // 发送过程数据到从站
         ecx_send_processdata(&ctx);
      }
   }
}

/** 从站错误处理线程
 * 这是一个独立的线程，用于监控和处理从站的状态变化
 * 
 * 功能：
 * - 监控工作计数器（WKC）错误
 * - 检查从站状态
 * - 处理从站错误（SAFE_OP + ERROR）
 * - 恢复从站到 OPERATIONAL 状态
 * - 处理从站丢失和恢复
 */
OSAL_THREAD_FUNC ecatcheck(void)
{
   int slaveix; // 从站索引

   // 主循环：持续监控从站状态
   while (1)
   {
      // 如果处于 OPERATIONAL 状态且检测到 WKC 错误或需要检查从站状态
      if (inOP && ((dowkccheck > 2) || ctx.grouplist[currentgroup].docheckstate))
      {
         /* 一个或多个从站没有响应 */
         ctx.grouplist[currentgroup].docheckstate = FALSE;
         // 读取所有从站的状态
         ecx_readstate(&ctx);
         // 遍历所有从站
         for (slaveix = 1; slaveix <= ctx.slavecount; slaveix++)
         {
            ec_slavet *slave = &ctx.slavelist[slaveix]; // 获取从站指针

            // 检查从站是否在当前组且状态不是 OPERATIONAL
            if ((slave->group == currentgroup) && (slave->state != EC_STATE_OPERATIONAL))
            {
               ctx.grouplist[currentgroup].docheckstate = TRUE;
               // 从站处于 SAFE_OP + ERROR 状态
               if (slave->state == (EC_STATE_SAFE_OP + EC_STATE_ERROR))
               {
                  printf("ERROR : slave %d is in SAFE_OP + ERROR, attempting ack.\n", slaveix);
                  slave->state = (EC_STATE_SAFE_OP + EC_STATE_ACK); // 设置 ACK 标志
                  ecx_writestate(&ctx, slaveix); // 写入状态
               }
               // 从站处于 SAFE_OP 状态
               else if (slave->state == EC_STATE_SAFE_OP)
               {
                  printf("WARNING : slave %d is in SAFE_OP, change to OPERATIONAL.\n", slaveix);
                  slave->state = EC_STATE_OPERATIONAL; // 设置为 OPERATIONAL
                  if (slave->mbxhandlerstate == ECT_MBXH_LOST) slave->mbxhandlerstate = ECT_MBXH_CYCLIC; // 恢复邮箱处理程序
                  ecx_writestate(&ctx, slaveix); // 写入状态
               }
               // 从站状态大于 NONE（已初始化但不是 OPERATIONAL）
               else if (slave->state > EC_STATE_NONE)
               {
                  // 尝试重新配置从站
                  if (ecx_reconfig_slave(&ctx, slaveix, EC_TIMEOUTMON) >= EC_STATE_PRE_OP)
                  {
                     slave->islost = FALSE; // 标记从站未丢失
                     printf("MESSAGE : slave %d reconfigured\n", slaveix);
                  }
               }
               // 从站未丢失但状态为 NONE
               else if (!slave->islost)
               {
                  /* 重新检查状态 */
                  ecx_statecheck(&ctx, slaveix, EC_STATE_OPERATIONAL, EC_TIMEOUTRET);
                  if (slave->state == EC_STATE_NONE)
                  {
                     slave->islost = TRUE; // 标记从站已丢失
                     slave->mbxhandlerstate = ECT_MBXH_LOST; // 设置邮箱处理程序状态为丢失
                     /* 清零该从站的输入数据 */
                     if (slave->Ibytes)
                     {
                        memset(slave->inputs, 0x00, slave->Ibytes);
                     }
                     printf("ERROR : slave %d lost\n", slaveix);
                  }
               }
            }
            // 从站已丢失
            if (slave->islost)
            {
               // 从站处于 INIT 或更低状态
               if (slave->state <= EC_STATE_INIT)
               {
                  // 尝试恢复从站
                  if (ecx_recover_slave(&ctx, slaveix, EC_TIMEOUTMON))
                  {
                     slave->islost = FALSE; // 标记从站已恢复
                     printf("MESSAGE : slave %d recovered\n", slaveix);
                  }
               }
               // 从站状态高于 INIT
               else
               {
                  slave->islost = FALSE; // 标记从站未丢失
                  printf("MESSAGE : slave %d found\n", slaveix);
               }
            }
         }
         // 如果没有从站需要检查状态
         if (!ctx.grouplist[currentgroup].docheckstate)
            printf("OK : all slaves resumed OPERATIONAL.\n");
         dowkccheck = 0; // 清除 WKC 错误计数
      }
      osal_usleep(10000); // 每 10ms 检查一次
   }
}

/** 将网络转换到 OPERATIONAL 状态
 * 这是 EtherCAT 主站启动的核心函数 相当于是配置并初始化从站
 * @param ifname 网络接口名称（如 "eth0"）
 * 
 * 功能：
 * - 初始化 EtherCAT 主站
 * - 枚举和配置从站
 * - 配置 PDO 映射
 * - 配置分布式时钟（DC）
 * - 启动邮箱处理程序
 * - 切换到 OPERATIONAL 状态
 * - 运行数据交换循环
 * - 清理并关闭
 */
void ecatbringup(char *ifname)
{
   printf("EtherCAT Startup\n");
   // 初始化 EtherCAT 主站，打开网络接口
   int rv = ecx_init(&ctx, ifname);
   if (rv) // 如果初始化成功
   {
      // 枚举并初始化所有从站，读取 EEPROM 信息， 这里会自动从INIT转换到PRE-OP
      ecx_config_init(&ctx);
      if (ctx.slavecount > 0) // 如果检测到从站
      {
         ec_groupt *group = &ctx.grouplist[0]; // 获取从站组指针

         /* 给所有从站注册 PO2SOconfig 回调
          * 必须在 ecx_config_init() 之后、ecx_config_map_group() 之前完成，
          * 否则要么 slavelist 还没填充，要么钩子点已经过去了。 */
         for (int s = 1; s <= ctx.slavecount; s++)
         {
            ctx.slavelist[s].PO2SOconfig = my_po2so_config;
         }
         printf("已为 %d 个从站注册 PO2SOconfig 回调\n", ctx.slavecount);

         // 配置 PDO 映射，将过程数据映射到 IOmap 缓冲区
         ecx_config_map_group(&ctx, IOmap, 0); // 这行代码相当于调用了整个ec_config文件，因为ecx_config_map_group是主API
         // 计算预期的工作计数器（输出 WKC * 2 + 输入 WKC）
         expectedWKC = (group->outputsWKC * 2) + group->inputsWKC;
         printf("%d slaves found and configured.\n", ctx.slavecount);

         // 显示 IO 分段信息
         printf("segments : %d : %d %d %d %d\n",
                group->nsegments,
                group->IOsegment[0],
                group->IOsegment[1],
                group->IOsegment[2],
                group->IOsegment[3]);

         /* 配置分布式时钟（DC） */
         mappingdone = 1; // 标记映射已完成
         ecx_configdc(&ctx); // 配置 DC，调用ec_dc文件的主API

         /* 将所有支持 CoE 的从站添加到循环邮箱处理程序 */
         int sdoslave = -1; // SDO 从站索引
         for (int si = 1; si <= ctx.slavecount; si++)
         {
            ec_slavet *slave = &ctx.slavelist[si]; // 获取从站指针
            if (slave->CoEdetails > 0) // 如果支持 CoE
            {
               ecx_slavembxcyclic(&ctx, si); // 添加到循环邮箱处理程序
               sdoslave = si; // 记录 SDO 从站索引
               printf(" Slave %d added to cyclic mailbox handler\n", si);
            }
         }

         /* 让网络同步到时钟 */
         dorun = 1; // 允许实时线程运行
         osal_usleep(1000000); // 等待 1 秒让网络稳定

         /* 切换到 OPERATIONAL 状态 */
         ctx.slavelist[0].state = EC_STATE_OPERATIONAL; // 设置主站状态
         ecx_writestate(&ctx, 0); // 写入状态到所有从站
         ecx_statecheck(&ctx, 0, EC_STATE_OPERATIONAL, EC_TIMEOUTSTATE); // 检查状态

         // 如果没有成功切换到 OPERATIONAL 状态
         if (ctx.slavelist[0].state != EC_STATE_OPERATIONAL)
         {
            ecx_readstate(&ctx); // 读取所有从站状态
            for (int si = 1; si <= ctx.slavecount; si++)
            {
               ec_slavet *slave = &ctx.slavelist[si]; // 获取从站指针
               if (slave->state != EC_STATE_OPERATIONAL) // 如果从站不在 OPERATIONAL 状态
               {
                  // 显示从站状态信息
                  printf("Slave %d State=0x%2.2x StatusCode=0x%4.4x : %s\n",
                         si,
                         slave->state,
                         slave->ALstatuscode,
                         ec_ALstatuscode2string(slave->ALstatuscode));
               }
            }
         }
         else // 成功切换到 OPERATIONAL 状态
         {
            int size; // 数据大小

            printf("EtherCAT OP\n");
            inOP = TRUE; // 设置运行状态标志

            /* 非循环循环：5000 次 * 20ms = 100 秒 */
            for (int i = 0; i < 5000; i++)
            {
               // 显示过程数据信息
               printf("Processdata cycle %5d , Wck %3d, DCtime %12" PRId64 ", dt %8" PRId64 ", O:",
                      cycle,
                      wkc,
                      ctx.DCtime,
                      timeerror);

               // 显示输出数据（最多 8 字节）
               size = group->Obytes < 8 ? group->Obytes : 8;
               for (int j = 0; j < size; j++)
               {
                  printf(" %2.2x", *(ctx.slavelist[0].outputs + j));
               }

               printf(" I:");
               // 显示输入数据（最多 8 字节）
               size = group->Ibytes < 8 ? group->Ibytes : 8;
               for (int j = 0; j < size; j++)
               {
                  printf(" %2.2x", *(ctx.slavelist[0].inputs + j));
               }

               printf("\r"); // 回车符，不换行
               fflush(stdout); // 刷新输出缓冲区
               /* 演示从其他线程进行 SDO 访问 */
               uint32_t value = 0;
               int size = sizeof(value);
               if (sdoslave > 0) // 如果存在 SDO 从站
               {
                  value = 0;
                  // 读取从站的设备类型（索引 0x1018，子索引 0x02）
                  int sdo_wkc = ecx_SDOread(&ctx, sdoslave, 0x1018, 0x02, FALSE, &size, &value, EC_TIMEOUTRXM);
                  (void)sdo_wkc; // 忽略返回值
               }

               osal_usleep(20000); // 延时 20ms
            }
            printf("\n"); // 换行
            dorun = 0; // 停止实时线程
            inOP = FALSE; // 清除运行状态标志
         }

         /* 切换到 SAFE_OP 状态 */
         printf("EtherCAT to SAFE_OP\n");
         ctx.slavelist[0].state = EC_STATE_SAFE_OP; // 设置状态
         ecx_writestate(&ctx, 0); // 写入状态
         ecx_statecheck(&ctx, 0, EC_STATE_SAFE_OP, EC_TIMEOUTSTATE); // 检查状态

         /* 切换到 INIT 状态 */
         printf("EtherCAT to INIT\n");
         ctx.slavelist[0].state = EC_STATE_INIT; // 设置状态
         ecx_writestate(&ctx, 0); // 写入状态
         ecx_statecheck(&ctx, 0, EC_STATE_INIT, EC_TIMEOUTSTATE); // 检查状态
      }
   }
}

/** 主函数
 * 程序入口点
 * @param argc 命令行参数数量
 * @param argv 命令行参数数组
 * 
 * 功能：
 * - 解析命令行参数
 * - 创建实时线程和错误检查线程
 * - 启动 EtherCAT 网络
 * - 显示可用适配器（如果未提供网络接口）
 * 
 * 用法：
 *   ec_sample ifname1 [cycletime]
 *   ifname = 网络接口名称（如 eth0）
 *   cycletime = 周期时间（微秒，可选）
 */
int main(int argc, char *argv[])
{
   printf("SOEM (Simple Open EtherCAT Master)\nec_sample\n");

   // 如果提供了第二个参数（周期时间）
   if (argc > 2)
      cycletime = atoi(argv[2]) * 1000; // 将微秒转换为纳秒

   // 如果提供了网络接口名称
   if (argc > 1)
   {
      /* 创建过程数据线程（实时线程） */
      osal_thread_create_rt(&threadrt, 128000, &ecatthread, NULL); // 调用了ecatthread函数
      /* 创建从站错误处理线程 */
      osal_thread_create(&thread1, 128000, &ecatcheck, NULL);
      /* 启动网络 */
      ecatbringup(argv[1]);
   }
   else // 未提供网络接口名称
   {
      ec_adaptert *adapter = NULL; // 适配器指针
      ec_adaptert *head = NULL; // 适配器链表头指针
      // 显示用法信息
      printf("Usage: ec_sample ifname1 [cycletime]\n");
      printf("ifname = eth0 for example\n");
      printf("cycletime in us\n");

      // 显示所有可用的网络适配器
      printf("\nAvailable adapters:\n");
      head = adapter = ec_find_adapters(); // 查找所有适配器
      while (adapter != NULL) // 遍历适配器链表
      {
         printf("    - %s  (%s)\n", adapter->name, adapter->desc); // 显示适配器名称和描述
         adapter = adapter->next; // 移动到下一个适配器
      }
      ec_free_adapters(head); // 释放适配器链表内存
   }

   printf("End program\n"); // 显示程序结束信息
   return (0); // 返回成功
}
