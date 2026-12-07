#pragma once

/**
 * @file PrometheusMetrics.h
 * @brief 汇总各模块指标为 Prometheus exposition 文本
 *
 * /metrics 或监控页拉取；内容含 process、eventloop、packet、logic 等。
 */

#include <string>

/**
 * 拼装完整 Prometheus text，供 /metrics 或监控转发。
 * map_metrics_text 由调用方准备。这里不读取地图注册表。
 * 这段文本插在逻辑指标之后、锁等待指标之前。
 */
std::string BuildPrometheusMetricsText(const std::string &map_metrics_text);
