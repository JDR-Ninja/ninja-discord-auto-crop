// Drives a running (portable, test-only) OBS through obs-websocket v5 to exercise the plugin
// against the fake Discord frames from make_frames.py. Test tooling only: the plugin itself
// never depends on obs-websocket.
//
// Usage: node drive_obs.mjs <password> <frames-dir> <out-dir> [secondsPerScenario]
//
// For every scenario it swaps the "Fake Discord" image (a size change behaves like a window
// resize), samples each participant source's reported size every 500 ms, and at the end saves a
// PNG screenshot of every participant plus the input.

import crypto from 'node:crypto';
import fs from 'node:fs';
import path from 'node:path';

const [, , password, framesDir, outDir, secondsArg] = process.argv;
const SECONDS = Number(secondsArg || 20);
const SLOTS = 6;
const INPUT = 'Fake Discord';
const SCENE = 'DAC Test';
const SEQUENCE = [
	's1_1920_4cam',
	's2_1280_4cam',
	's1_1920_4cam',
	's3_1920_3cam',
	's4_1920_6cam',
	's5_1600_1000_4cam',
	's6_1920_4cam_lb',
];

fs.mkdirSync(outDir, { recursive: true });

const ws = new WebSocket('ws://127.0.0.1:4455', 'obswebsocket.json');
const pending = new Map();
let nextId = 1;

function request(requestType, requestData = {}) {
	const requestId = String(nextId++);
	ws.send(JSON.stringify({ op: 6, d: { requestType, requestId, requestData } }));
	return new Promise((resolve, reject) => {
		pending.set(requestId, { resolve, reject, requestType });
	});
}

const identified = new Promise((resolve, reject) => {
	ws.onerror = (e) => reject(new Error('websocket error: ' + (e.message || e.type)));
	ws.onmessage = (event) => {
		const msg = JSON.parse(event.data);
		if (msg.op === 0) {
			const d = { rpcVersion: 1, eventSubscriptions: 0 };
			if (msg.d.authentication) {
				const { challenge, salt } = msg.d.authentication;
				const secret = crypto.createHash('sha256').update(password + salt).digest('base64');
				d.authentication = crypto.createHash('sha256').update(secret + challenge).digest('base64');
			}
			ws.send(JSON.stringify({ op: 1, d }));
		} else if (msg.op === 2) {
			resolve();
		} else if (msg.op === 7) {
			const p = pending.get(msg.d.requestId);
			if (!p) return;
			pending.delete(msg.d.requestId);
			if (msg.d.requestStatus.result) p.resolve(msg.d.responseData || {});
			else p.reject(new Error(`${p.requestType}: ${msg.d.requestStatus.code} ${msg.d.requestStatus.comment || ''}`));
		}
	};
});

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

async function tryRequest(type, data) {
	try {
		return await request(type, data);
	} catch (e) {
		return { error: e.message };
	}
}

async function saveScreenshot(sourceName, file) {
	const r = await tryRequest('GetSourceScreenshot', { sourceName, imageFormat: 'png' });
	if (r.error || !r.imageData) return r.error || 'no image';
	fs.writeFileSync(file, Buffer.from(r.imageData.split(',')[1], 'base64'));
	return null;
}

async function main() {
	await identified;
	const version = await request('GetVersion');
	console.log('obs', version.obsVersion, 'websocket', version.obsWebSocketVersion);

	const scenes = await request('GetSceneList');
	if (!scenes.scenes.some((s) => s.sceneName === SCENE)) await request('CreateScene', { sceneName: SCENE });
	await request('SetCurrentProgramScene', { sceneName: SCENE });

	const firstFile = path.resolve(framesDir, SEQUENCE[0] + '.png');
	const inputs = (await request('GetInputList')).inputs.map((i) => i.inputName);
	if (!inputs.includes(INPUT))
		await request('CreateInput', { sceneName: SCENE, inputName: INPUT, inputKind: 'image_source', inputSettings: { file: firstFile } });
	else await request('SetInputSettings', { inputName: INPUT, inputSettings: { file: firstFile } });

	const items = {};
	for (let slot = 1; slot <= SLOTS; ++slot) {
		const name = `Discord Participant ${slot}`;
		if (!inputs.includes(name)) {
			const r = await request('CreateInput', {
				sceneName: SCENE,
				inputName: name,
				inputKind: 'discord_participant_source',
				inputSettings: { slot },
			});
			items[name] = r.sceneItemId;
		} else {
			items[name] = (await request('GetSceneItemId', { sceneName: SCENE, sourceName: name })).sceneItemId;
		}
	}

	// Same tile as slot 1, but with a fixed 1280x720 output: its size must never change.
	const fixedName = 'Discord Participant 1 Fixed';
	const fixedSettings = { slot: 1, size_mode: 'fixed', output_width: 1280, output_height: 720 };
	if (!inputs.includes(fixedName)) {
		const r = await request('CreateInput', {
			sceneName: SCENE,
			inputName: fixedName,
			inputKind: 'discord_participant_source',
			inputSettings: fixedSettings,
		});
		items[fixedName] = r.sceneItemId;
	} else {
		await request('SetInputSettings', { inputName: fixedName, inputSettings: fixedSettings });
		items[fixedName] = (await request('GetSceneItemId', { sceneName: SCENE, sourceName: fixedName })).sceneItemId;
	}

	const timeline = [];
	const t0 = Date.now();
	for (const [step, scenario] of SEQUENCE.entries()) {
		await request('SetInputSettings', { inputName: INPUT, inputSettings: { file: path.resolve(framesDir, scenario + '.png') } });
		const switchedAt = Date.now();
		console.log(`step ${step}: ${scenario}`);
		while (Date.now() - switchedAt < SECONDS * 1000) {
			const sample = { step, scenario, t: (Date.now() - switchedAt) / 1000, sizes: {} };
			for (const [name, id] of Object.entries(items)) {
				const tr = await tryRequest('GetSceneItemTransform', { sceneName: SCENE, sceneItemId: id });
				sample.sizes[name] = tr.error ? null : [tr.sceneItemTransform.sourceWidth, tr.sceneItemTransform.sourceHeight];
			}
			timeline.push(sample);
			await sleep(250);
		}
		const dir = path.join(outDir, `step${step}_${scenario}`);
		fs.mkdirSync(dir, { recursive: true });
		await saveScreenshot(INPUT, path.join(dir, 'input.png'));
		for (const name of Object.keys(items)) {
			const err = await saveScreenshot(name, path.join(dir, name.replace(/ /g, '_') + '.png'));
			if (err) console.log(`  ${name}: ${err}`);
		}
	}

	fs.writeFileSync(path.join(outDir, 'timeline.json'), JSON.stringify({ startedAt: t0, seconds: SECONDS, timeline }, null, 1));
	console.log('done in', ((Date.now() - t0) / 1000).toFixed(0), 's');
	ws.close();
}

main().catch((e) => {
	console.error(e.message);
	process.exit(1);
});
