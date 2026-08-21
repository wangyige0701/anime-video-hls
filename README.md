## HLS

```
                    输入 MP4 / MKV
                           │
                           ▼
                 avformat_find_stream_info
                           │
              ┌────────────┴────────────┐
              │                         │
              ▼                         ▼
           主视频                       字幕
              │                         │
              ▼                         ▼
        扫描所有 KEY                    解析
              │                         │
              ▼                         ▼
       ┌──────────────┐          SubtitleTrack
       │ HlsSegment[] │                │
       └──────┬───────┘                │
              │                        │
      ┌───────┴────────┐               │
      │                │               │
      ▼                ▼               ▼
 start_pts          end_pts        VTT segments
      │                │               │
      └───────┬────────┘               │
              │                        │
              ▼                        ▼
          media.m3u8              subtitle.m3u8
              │
              │ 请求 N.ts
              ▼
        acquireCtx()
              │
              ▼
    avformat_seek_file()
      BACKWARD
              │
              ▼
     可能落在更早 KEY
              │
              ▼
    丢弃 pkt.pts < start_pts
              │
              ▼
      等待真正的 KEY
              │
              ▼
       video_started
              │
       ┌──────┴──────┐
       │             │
      Video         Audio
       │             │
       ▼             │
      BSF            │
       │             │
       └──────┬──────┘
              ▼
    av_packet_rescale_ts()
              │
              ▼
       MPEG-TS muxer
              │
              ▼
        memory buffer
              │
              ▼
          Node Buffer
```
