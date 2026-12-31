// The web version's way to the network: the only code here that calls fetch().
//
// READ-ONLY. Slack is asked nothing but the calls named in the page's content
// security policy (shell.html, connect-src), so the browser itself refuses
// what this file might let through by mistake. Every other call is answered
// here with an error and never leaves the page.
if (typeof window != 'undefined') {
  const API = 'https://slack.com/api/';
  const policy = document.querySelector('meta[http-equiv="Content-Security-Policy"]').content;
  const readable = new Set(policy.split(/[\s;]+/).filter(s => s.startsWith(API)).map(s => s.slice(API.length)));
  // Slack's own answer to an app's token for the calls only its clients may
  // make: msga then leaves that feature out.
  const CLIENT_ONLY = /\.(list|get|info|feed|counts|userBoot|getView|getTimestamps)$/;
  const refused = method => JSON.stringify({ok: false, error: CLIENT_ONLY.test(method) ? 'not_allowed_token_type' : 'this trial can only read'});

  // A Slack call: {status, headers, body}. The token goes in the body, as
  // Slack lets no page send it in a header.
  Module.slackCall = async (method, token, form, signal) => {
    if (!readable.has(method)) return {status: 200, headers: '', body: new TextEncoder().encode(refused(method))};
    const body = new URLSearchParams(form);
    body.set('token', token);
    return answer(await fetch(API + method, {method: 'POST', body, signal, credentials: 'omit', referrerPolicy: 'no-referrer'}));
  };
  const answer = async r => {
    let headers = '';
    r.headers.forEach((v, k) => { if (k != 'content-encoding' && k != 'content-length') headers += k + ': ' + v + '\n'; });
    return {status: r.status, headers, body: new Uint8Array(await r.arrayBuffer())};
  };
  const ask = (method, url, headers, body, signal) => {
    const u = new URL(url), auth = /^authorization: *bearer +(.*)$/im.exec(headers);
    if (u.protocol == 'https:' && /(^|\.)slack\.com$/.test(u.hostname) && u.pathname.startsWith('/api/'))
      return Module.slackCall(u.pathname.slice(5), auth ? auth[1] : '', body, signal);
    // Everything else (avatars, emoji) is a plain look at a public address.
    if (method != 'GET' || auth || /^cookie:/im.test(headers)) throw new Error('not possible in the browser');
    return fetch(url, {signal, credentials: 'omit', referrerPolicy: 'no-referrer'}).then(answer);
  };

  const running = new Map();
  const bytes = () => new Uint8Array(wasmMemory.buffer);
  const give = b => { const p = _malloc(b.length + 1); bytes().set(b, p); bytes()[p + b.length] = 0; return p; };
  Module.httpStart = (id, method, url, headers, p, n) => {
    const stop = new AbortController(), body = new TextDecoder().decode(bytes().slice(p, p + n));
    running.set(id, stop);
    const done = (status, head, data) => {
      if (running.get(id) !== stop) return; // stopped: its memory is gone
      running.delete(id);
      Module._web_http_done(id, status, give(new TextEncoder().encode(head)), give(data), data.length);
    };
    (async () => ask(method, url, headers, body, stop.signal))().then(
      r => done(r.status, r.headers, r.body), e => done(0, String(e.message || e), new Uint8Array(0)));
  };
  Module.httpStop = id => { const s = running.get(id); running.delete(id); if (s) s.abort(); };
}
