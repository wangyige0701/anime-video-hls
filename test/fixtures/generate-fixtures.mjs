// 生成原生集成测试用的小样本视频（不提交大文件，由本脚本现场产出）。
//
// 样本都只有几秒到十几秒、320x180：
//   open-gop.mkv   —— 关键帧使用 CRA（open GOP），复现"分片起点拿不到 dts"的条件；
//   closed-gop.mkv —— 常规 closed GOP + B 帧，用于确认正常片源的时间戳不被改动；
//   flac-ass.mkv   —— FLAC 音轨 + ASS 字幕，覆盖非白名单音频转 AAC 与字幕 WebVTT 链路。
//
// 需要 PATH 里有 ffmpeg（或用 FFMPEG 环境变量指定）。生成结果被 Git 忽略前请先加到仓库，
// 测试默认读取 test/fixtures/*.mkv。

import { spawnSync } from 'node:child_process';
import { mkdirSync, mkdtempSync, rmSync, statSync, writeFileSync } from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const here = path.dirname(fileURLToPath(import.meta.url));
const outDir = path.join(here);
const ffmpeg = process.env.FFMPEG || 'ffmpeg';

mkdirSync(outDir, { recursive: true });

const cases = [
	{
		name: 'open-gop.mkv',
		params: 'keyint=48:min-keyint=48:open-gop=1:bframes=4:scenecut=0:log-level=error',
	},
	{
		name: 'closed-gop.mkv',
		params: 'keyint=48:min-keyint=48:open-gop=0:bframes=3:scenecut=0:log-level=error',
	},
];

for (const item of cases) {
	const output = path.join(outDir, item.name);
	const args = [
		'-y',
		'-v',
		'error',
		'-f',
		'lavfi',
		'-i',
		'testsrc2=size=320x180:rate=24000/1001',
		'-f',
		'lavfi',
		'-i',
		'sine=frequency=440:sample_rate=48000',
		'-t',
		'12',
		'-c:v',
		'libx265',
		'-preset',
		'veryfast',
		'-pix_fmt',
		'yuv420p',
		'-x265-params',
		item.params,
		'-c:a',
		'aac',
		'-b:a',
		'48k',
		'-ac',
		'2',
		'-shortest',
		output,
	];

	const result = spawnSync(ffmpeg, args, { stdio: 'inherit' });
	if (result.status !== 0) {
		console.error(`生成 ${item.name} 失败：${ffmpeg} 退出码 ${result.status}`);
		process.exit(1);
	}
	const size = statSync(output).size;
	console.log(`${item.name} -> ${(size / 1024).toFixed(1)} KiB`);
}

// 非白名单音频（FLAC）需要 HlsAudioTranscoder 实时转 AAC；ASS 字幕覆盖 parseAss / VTT 输出。
const subDir = mkdtempSync(path.join(os.tmpdir(), 'hls-fixture-'));
const subFile = path.join(subDir, 'subtitle.ass');
writeFileSync(
	subFile,
	`[Script Info]
ScriptType: v4.00+
PlayResX: 320
PlayResY: 180

[V4+ Styles]
Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, MarginL, MarginR, MarginV, Encoding
Style: Default,Arial,20,&H00FFFFFF,&H000000FF,&H00000000,&H00000000,0,0,0,0,100,100,0,0,1,1,0,2,10,10,10,1

[Events]
Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text
Dialogue: 0,0:00:01.00,0:00:06.00,Default,,0,0,0,,{\\an8}Hello ASS\\NSecond line
Dialogue: 0,0:00:03.00,0:00:04.50,Default,,0,0,0,,Crosses boundary
`,
	'utf8',
);
try {
	const output = path.join(outDir, 'flac-ass.mkv');
	const args = [
		'-y',
		'-v',
		'error',
		'-f',
		'lavfi',
		'-i',
		'testsrc2=size=320x180:rate=24000/1001',
		'-f',
		'lavfi',
		'-i',
		'sine=frequency=440:sample_rate=48000',
		'-i',
		subFile,
		'-t',
		'6',
		'-map',
		'0:v:0',
		'-map',
		'1:a:0',
		'-map',
		'2:s:0',
		'-c:v',
		'libx265',
		'-preset',
		'veryfast',
		'-pix_fmt',
		'yuv420p',
		'-x265-params',
		'keyint=48:min-keyint=48:open-gop=0:bframes=3:scenecut=0:log-level=error',
		'-c:a',
		'flac',
		'-c:s',
		'copy',
		output,
	];
	const result = spawnSync(ffmpeg, args, { stdio: 'inherit' });
	if (result.status !== 0) {
		console.error(`生成 flac-ass.mkv 失败：${ffmpeg} 退出码 ${result.status}`);
		process.exit(1);
	}
	const size = statSync(output).size;
	console.log(`flac-ass.mkv -> ${(size / 1024).toFixed(1)} KiB`);
} finally {
	rmSync(subDir, { recursive: true, force: true });
}
