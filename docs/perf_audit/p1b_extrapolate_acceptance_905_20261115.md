# P1b（呈现墙钟步进）905 验收（2026-11-15）

客户端：`docs/archive/data/export-20261115-002756/`  
服务端 A/B：`/root/metrics_P1b_905_{A,B}/`

## 结论

墙钟呈现步进 **略好于** 上一轮 P1@905，但 **仍明显差于纯 P0**，服务端 AOI 量几乎没降，`drifted` 仍主导。C1b 不够，需继续修「Move emit 与呈现时钟不同步」。

| 指标 | 基线 | P0 | P1@905 | **P1b@905** |
|------|------|-----|--------|-------------|
| timeout | 16.8% | **2.65%** | 4.79% | **3.47%** |
| rpc p99 ms | 1884 | 1839 | 1935 | 1896 |
| AOI move/s | ~2514 | ~717 | ~681 | **~673** |
| AOI share | ~74% | ~56% | ~58% | **~57%** |
| `aoi_start_ms` ratio | 0 | 0 | 1 | **1** |
| Δemit | — | — | drifted≫vel | **仍 drifted≫vel** |

## 下一步

AllowMoveAoi/Emit 成功时同步 `subject.last_present_ms = now`，避免 Move 插缝广播后呈现仍按「距上次呈现」迈大步。
