/**
* @file    error.h
* @brief   gmsdk 错误码定义
* @version v3.0.0
*
*/

#ifndef GMSDK_ERROR_H
#define GMSDK_ERROR_H

/* 通用错误 1000～1099 */

#define SUCCESS                             0       // "成功"
#define ERR_INVALID_TOKEN                   1000    // "错误或无效的token"
#define ERR_CONNECT_TERM_SERV               1001    // "无法连接到终端服务"
#define ERR_CONNECT_HISTORY_SERV            1002    // "无法连接到历史行情服务"
#define ERR_QUERY_SERVER_ADDR_ERROR         1010    // "无法获取掘金服务器地址列表"
#define ERR_PARSE_MASSAGE                   1011    // "消息包解析错误"
#define ERR_PARSE_NETWORK_MASSAGE           1012    // "网络消息包解析错误"
#define ERR_CALL_TRADE_SERVICE              1013    // "交易服务调用错误"
#define ERR_CALL_HISTORY_SERVICE            1014    // "历史行情服务调用错误"
#define ERR_CALL_STRATEGY_SERIVCE           1015    // "策略服务调用错误"
#define ERR_CALL_RTCONFIG_SERIVCE           1016    // "动态参数调用错误"
#define ERR_CALL_FUNDMENTAL_SERVICE         1017    // "基本面数据服务调用错误"
#define ERR_CALL_BACKTEST_SERVICE           1018    // "回测服务调用错误"
#define ERR_CALL_TRADEGW_SERIVCE            1019    // "交易网关服务调用错误"
#define ERR_INVALID_ACCOUNT_ID              1020    // "无效的ACCOUNT_ID"
#define ERR_INVALID_DATE                    1021    // "非法日期格式"
#define ERR_TIMEOUT                         1022    // "执行超时"
#define ERR_TOO_MANY_REQUESTS               1023    // "执行过于频繁，服务拒绝请求"
#define ERR_GET_ORGCODE                     1024    // "获取orgcode错误"
#define ERR_CONNECT_AUTH_SERV               1025    // "无法连接到认证服务"
#define ERR_UPDATE_ENTOKEN                  1026    // "更新令牌错误"
#define ERR_INVALID_PAPAM_INPUT             1027    // "输入参数错误"
#define ERR_NOT_SUPPORT_SERVICE             1028    // "不支持的服务"
#define ERR_OVERRIDE_MAX_SETTING            1029    // "超出最大限制设置"
#define ERR_FUNC_NO_SUPPORT_MODE            1030    // "该函数不支持在当前策略运行模式"
#define ERR_BUS_INIT_FAIL                   1031    // "初始化BUS失败"

/* 交易部分 1100～1199 */ 

#define ERR_TD_LIVE_CONNECT                 1100    // "交易消息服务连接失败"
#define ERR_TD_LIVE_CONNECT_LOST            1101    // "交易消息服务断开"

/* 数据部分 1200～1299*/

#define ERR_MD_LIVE_CONNECT                 1200    // "实时行情服务连接失败"
#define ERR_MD_LIVE_CONNECT_LOST            1201    // "实时行情服务连接断开"
#define ERR_MD_LIVE_SUBSCRIBE_FAIL          1202    // "订阅实时行情失败"
#define ERR_MD_CTP_CONNECT_TIMEOUT          1203    // "连接CTP行情服务超时"
#define ERR_MD_CTP_MODULE_LOST              1204    // "不支持CTP行情模块"

/*回测部分 1300~1399*/

#define ERR_BT_BEGIN                        1300    // "初始化回测失败，可能是终端未启动或无法连接到终端"
#define ERR_BT_INVALID_TIMESPAN             1301    // "回测时间区间错误"
#define ERR_BT_READ_CACHE_ERROR             1302    // "回测读取缓存数据错误"
#define ERR_BT_WRITE_CACHE_ERROR            1303    // "回测写入缓存数据错误"

/*新增*/

#define ERR_PERMISSION_DENIED                       2001    // "用户无此数据接口权限"
#define ERR_PAPAM_PERMISSION_DENIED                 2002    // "超出业务授权"
#define ERR_MD_LIVE_SUBSCRIBE_PERMISSION_DENIED     2003    // "订阅实时行情失败"
#define ERR_SPEED_TOO_FAST                          3001    // "流控"

/*合规*/

#define ERR_APS_NOT_TERM_REJECT             61001   // "APS非终端启动拒绝"
#define ERR_APS_NOT_TERM_WARN               61002   // "APS非终端启动警告"
#define ERR_APS_NET_REJECT                  62001   // "APS网络访问拒绝"
#define ERR_APS_NET_WARN                    62002   // "APS网络访问警告"
#define ERR_APS_FILE_REJECT                 63001   // "APS文件访问拒绝"
#define ERR_APS_FILE_WARN                   63002   // "APS文件读取警告"
#define ERR_APS_LINUX_REJECT                64001   // "LINUX系统不支持"

/*持久化组件*/

#define ERR_PERSIST_INIT_ERROR              71001   // "Persist组件初始化失败"
#define ERR_PERSIST_NOT_INIT                71002   // "Persist组件未初始化"
#define ERR_PERSIST_KEY_ERROR               71003   // "KEY过长或为空"
#define ERR_PERSIST_STSTEM_ERROR            71004   // "Persist系统错误"
#define ERR_PERSIST_USING                   71005   // "bucket正在使用中，无法删除"
#define ERR_PERSIST_INIT_ALREADY            71006   // "Persist组件已初始化，不能再初始化别的bucket"
#define ERR_PERSIST_VALUE_ERROR             71007   // "VALUE过长或为空"

/*内部*/
#define ERR_SHSE_MARKET_PRICE_PROTECT               990001 // "上交所股票市价单未指定保护价格"

#endif
