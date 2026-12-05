// 生成原生集成测试用的小样本视频（不提交大文件，由本脚本现场产出）。
//
// 两个样本都只有十几秒、320x180：
//   open-gop.mkv   —— 关键帧使用 CRA（open GOP），复现"分片起点拿不到 dts"的条件；
//   closed-gop.mkv —— 常规 closed GOP + B 帧，用于确认正常片源的时间戳不被改动。
//
// 需要 PATH 里有 ffmpeg（或用 FFMPEG 环境变量指定）。生成结果被 Git 忽略前请先加到仓库，
// 测试默认读取 test/fixtures/*.mkv。

import { spawnSync } from 'node:child_process';
import { mkdirSync, statSync } from 'node:fs';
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
