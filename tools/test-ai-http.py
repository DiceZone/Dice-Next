"""Local HTTP integration: python tools/test-ai-http.py <dice-next-tests executable>.

No real provider, account, API key, bot listener or external image is used.
Two test processes share the system temp directory to exercise request isolation.
"""
import base64
import json
import os
from pathlib import Path
import subprocess
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

requests = []
group_requests = []
errors = []
lock = threading.Lock()


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def respond(self, payload):
        data = json.dumps(payload).encode()
        self.send_response(200)
        self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_POST(self):
        try:
            body = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
            if body['model'] == 'group-review':
                messages = body['messages']
                system, user = messages[0]['content'], messages[-1]['content']
                if user.startswith('{'):   # 发送前复核
                    turn = json.loads(user)
                    followup, = turn['随后群聊']
                    assert turn['拟回复'] == '今晚八点。'
                    answered = followup['内容'] == '今晚八点'
                    assert followup['引用原问题'] == answered
                    response = {'status': 'answered' if answered else 'keep', 'evidence': 1 if answered else 0}
                elif '【要判断的发言】' in user:   # 是否接话
                    assert [m['role'] for m in messages] == ['system', 'user']
                    assert '只在讨论团务时主动接话' in system
                    transcript, _, turn = user.partition('【要判断的发言】\n')
                    if '走左边。' in turn:
                        assert '你：要走哪条路？\n丙：你家网络也掉线了？\n甲：走左边。' in transcript
                        assert '它刚和「甲」说过话' in system
                        response = {'audience': 'bot', 'action': 'reply', 'target': 1}
                    elif '主持人：八点集合' in transcript:
                        assert transcript.index('今晚几点开团？') < transcript.index('八点集合') and '主持人' not in turn
                        response = {'audience': 'bot', 'action': 'skip'}
                    elif '你家网络也断了吗' in turn:
                        assert '没有人点名叫它' in system
                        response = {'audience': 'others', 'action': 'reply'}
                    else:
                        assert turn == '1. 甲：今晚几点开团？\n', turn
                        response = {'audience': 'bot', 'action': 'reply', 'target': 1}
                else:   # 生成回复
                    assert user.endswith('）') and '（轮到你说话。' in user
                    assert '不超过 170 个字' in system and body['max_tokens'] == 200 * 2 + 1024
                    if '蓝图' in user:
                        assert '乙（引用 甲：这是我的地图（图片识别结果，可能有误：红图））：' in user
                        cue = user[user.index('（轮到你说话。'):]
                        assert cue.count('乙在跟你说') == 1 and '甲在跟你说' not in cue
                        response = '乙，蓝图画的是港口。'
                    else:
                        assert [m['role'] for m in messages] == ['system', 'user', 'assistant', 'user']
                        assert messages[2]['content'] == '要走哪条路？' and '丙：你家网络也掉线了？' in user
                        response = '[跳过]' if '嗯嗯' in user else '那就走左边的小路。'
                with lock:
                    group_requests.append(response.get('status', 'plan') if isinstance(response, dict) else 'reply')
                content = json.dumps(response) if isinstance(response, dict) else response
                self.respond({'choices': [{'finish_reason': 'stop', 'message': {'content': content}}]})
                return
            parts = body['messages'][0]['content']
            tag = parts[0]['text']
            assert tag in ('process-one', 'process-two'), tag
            assert body['thinking'] == {'type': 'disabled'}, body
            assert body['max_tokens'] == 4096, body['max_tokens']
            image = parts[1]['image_url']['url']
            assert image.startswith('data:image/png;base64,')
            assert base64.b64decode(image.split(',', 1)[1]) == b'\x89PNG\r\n\x1a\n' + tag.encode()
            model = body['model']
            assert model in ('empty', 'complete')
            with lock:
                requests.append((tag, model))
            time.sleep(0.1)
            empty = model == 'empty'
            payload = {'choices': [{'finish_reason': 'length' if empty else 'stop', 'message': {
                'content': '' if empty else 'image-' + tag, 'reasoning_content': 'unfinished' if empty else ''}}],
                'usage': {'prompt_tokens': 100, 'completion_tokens': 300 if empty else 40}}
            self.respond(payload)
        except Exception as exc:
            with lock:
                errors.append(str(exc))
            self.send_error(500)


def main():
    executable = Path(sys.argv[1]).resolve(strict=True)
    server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    children = []
    try:
        for tag in ('process-one', 'process-two'):
            env = dict(os.environ, DICENEXT_TEST_FILTER='AiHttpIntegration',
                       DICENEXT_AI_TEST_ENDPOINT=f'http://127.0.0.1:{server.server_port}', DICENEXT_AI_TEST_TAG=tag)
            # 仅用于本机测试，程序路径由执行者给出。
            # nosemgrep: python.lang.security.audit.dangerous-subprocess-use-tainted-env-args.dangerous-subprocess-use-tainted-env-args
            children.append(subprocess.Popen([str(executable)], cwd=executable.parent, env=env,
                                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT))
        for child in children:
            output, _ = child.communicate(timeout=60)
            assert child.returncode == 0, output.decode('utf-8', errors='replace')
        assert not errors, errors
        for tag in ('process-one', 'process-two'):
            assert [model for owner, model in requests if owner == tag] == ['empty', 'complete', 'empty', 'complete'], requests
        assert sorted(group_requests) == sorted((['answered', 'keep'] + ['plan'] * 4 + ['reply'] * 3) * 2), group_requests
        print('PASS: own replies as assistant turns, unmentioned follow-up, silent reply, late KP answer in transcript')
        print('PASS: persona, peer conversations, selected speaker and quoted images, resolved and unrelated follow-ups')
        print('PASS: concurrent processes, Base64 identity, request options, truncated-output fallback, billed failures, cache reuse/invalidation')
    finally:
        for child in children:
            if child.poll() is None:
                child.kill()
                child.wait()
        server.shutdown()
        server.server_close()


if __name__ == '__main__':
    main()
