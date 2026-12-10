// Issue auto-moderator: catches the "here's the fix, paste this into PowerShell" / "download this fix.zip"
// malware comments that bots post on GitHub issues, and removes them before people act on them.
//
// Called from .github/workflows/automod.yml through actions/github-script. Nothing here ever downloads,
// opens or runs anything a comment links to: links are judged by their text (domain, file extension) only.
// Attached files are checked separately by scan-attachments.sh, inside the Actions runner, without running them.
//
// Verdicts:
//   remove  -> comment deleted (issue body: replaced with a notice, issue closed and locked), one warning
//              reply per issue, author blocked if the MOD_TOKEN secret is set.
//   hide    -> comment minimized as spam + "security-review" label, for Willie to look at.
//   flag    -> "security-review" label only (prompt-injection style text, odd links from known users).
//   ok      -> nothing.
// Every decision is written to the job summary (Actions run page) with the rules that matched, so a false
// positive can be traced to the exact rule. URLs there are defanged (hxxps, [.]) so nobody clicks them.

'use strict';

const TRUSTED = new Set(['OWNER', 'MEMBER', 'COLLABORATOR']);
const LABEL = 'security-review';
const WARN_MARKER = '<!-- sim-qvfr:automod-warning -->';

// Links we never judge: this repo, GitHub itself, and the official vendor sites the issues talk about.
const SAFE_HOSTS = [
  'github.com', 'user-images.githubusercontent.com', 'private-user-images.githubusercontent.com',
  'avatars.githubusercontent.com', 'raw.githubusercontent.com', 'githubusercontent.com',
  'microsoft.com', 'learn.microsoft.com', 'nvidia.com', 'amd.com', 'steampowered.com', 'steamcommunity.com',
  'khronos.org', 'pimax.com', 'varjo.com', 'meta.com', 'znix.xyz', 'discord.gg', 'discord.com',
  'youtube.com', 'youtu.be', 'imgur.com', 'i.imgur.com', 'reddit.com', 'racedepartment.com', 'overtake.gg',
  'mbucchia.github.io', 'formula-simracing.net', 'x-plane.com', 'assettocorsa.gg', 'lemansultimate.com',
];
// Anonymous file hosts and paste sites: where the "fix.zip" payloads live.
const FILE_HOSTS = [
  'mediafire.com', 'mega.nz', 'mega.io', 'gofile.io', 'pixeldrain.com', 'anonfiles.com', 'sendspace.com',
  'catbox.moe', 'files.catbox.moe', 'litter.catbox.moe', 'transfer.sh', 'wetransfer.com', 'we.tl',
  'filebin.net', 'file.io', 'uploadnow.io', 'krakenfiles.com', 'workupload.com', 'zippyshare.com',
  'qiwi.gg', 'buzzheavier.com', 'upload.ee', 'dosya.co', 'filetransfer.io', 'temp.sh', 'bashupload.com',
  'paste.ee', 'pastebin.com', 'rentry.co', 'hastebin.com', 'ghostbin.co', 'controlc.com',
];
// Mainstream cloud drives: real users share replays and big logs here, so they only count with other signs.
const CLOUD_DRIVES = [
  'dropbox.com', 'dl.dropboxusercontent.com', 'drive.google.com', 'docs.google.com', '1drv.ms',
  'onedrive.live.com', 'sharepoint.com', 'box.com', 'icedrive.net', 'terabox.com', 'yadi.sk', 'disk.yandex.ru',
];
const SHORTENERS = [
  'bit.ly', 'tinyurl.com', 't.co', 'cutt.ly', 'is.gd', 'rb.gy', 'shorturl.at', 'goo.gl', 'ow.ly', 'tiny.cc',
  'rebrand.ly', 'v.gd', 'bl.ink', 'short.io', 'shorte.st', 'adf.ly', 'linktr.ee', 'lnkd.in', 's.id', 't.ly',
  'clck.ru', 'qrco.de', 'urlz.fr', 'surl.li', 'u.to',
];
// Cheap TLDs these campaigns rotate through (winsys.sbs, sysc*.sbs, ...).
const BAD_TLDS = ['sbs', 'xyz', 'top', 'click', 'lol', 'icu', 'cfd', 'shop', 'site', 'online', 'live', 'fun',
                  'cyou', 'rest', 'bond', 'quest', 'buzz', 'monster', 'beauty', 'hair', 'skin', 'makeup',
                  'motorcycles', 'boats', 'yachts', 'autos', 'homes', 'ru', 'su', 'tk', 'ml', 'ga', 'cf', 'gq',
                  'zip', 'mov', 'run', 'pw', 'ws', 'cc', 'in.net', 'store', 'space', 'website', 'tech'];
const EXEC_EXT = /\.(exe|msi|msix|scr|bat|cmd|ps1|psm1|vbs|vbe|js|jse|wsf|wsh|hta|lnk|jar|apk|dmg|pif|com|cpl|reg|dll|sys|iso|img|vhdx?|appx|appinstaller|application|url|library-ms|search-ms)(?:$|[?#\/])/i;
const ARCHIVE_EXT = /\.(zip|rar|7z|tar|gz|tgz|bz2|xz|cab|arj|ace|z|lzh|zipx)(?:$|[?#\/])/i;

// Command tricks: "open PowerShell and paste this". Any one of these from a non-maintainer is a remove.
const COMMAND_RULES = [
  ['powershell-iex', /\b(iex|invoke-expression)\b\s*[\(\$'"\[]/i],
  ['powershell-download', /\b(irm|iwr|invoke-restmethod|invoke-webrequest|downloadstring|downloadfile|downloaddata|start-bitstransfer|net\.webclient|system\.net\.http)\b/i],
  ['powershell-encoded', /\bpowershell(?:\.exe)?\b[^\n]{0,80}\s-(?:e|ec|en|enc|enco|encodedcommand)\s+[A-Za-z0-9+/=]{16,}/i],
  ['powershell-hidden', /\b-w(?:indowstyle)?\s+h(?:idden)?\b/i],
  ['format-obfuscation', /["'][^"'\n]{0,40}\{0\}[^"'\n]{0,40}["']\s*-f\s+["']/i],
  ['base64-decode', /frombase64string|\[convert\]::|base64\s+-d\b|certutil\s+[-\/]decode/i],
  ['lolbin', /\b(mshta|bitsadmin|regsvr32|rundll32|wmic\s+process\s+call|cmstp|msiexec\s+\/i\s+https?:)\b|certutil(?:\.exe)?\s+[-\/]urlcache/i],
  ['curl-pipe-shell', /\b(curl|wget)\b[^\n|]{0,200}\|\s*(sudo\s+)?(ba|z|da)?sh\b/i],
];
// "I had the same problem, this fixed it, download here" phrasing.
// (Telling someone to open PowerShell and paste is a lure, not proof: a real user may suggest "sfc /scannow".)
const LURE_RULES = [
  ['lure-run-dialog-paste', /\b(win(?:dows)?\s*(?:key\s*)?\+\s*[rx]|run\s+dialog|press\s+win)\b[\s\S]{0,300}\b(paste|ctrl\s*\+\s*v|type\s+this|enter\s+this)\b/i],
  ['lure-paste-into-terminal', /\b(open|launch|start)\s+(windows\s+)?(powershell|terminal|cmd|command\s+prompt)\b[\s\S]{0,200}\b(paste|copy)\b/i],
  ['lure-same-issue-fixed', /\b(i\s+(had|hit|got|have)\s+the\s+same|same\s+(issue|problem|thing)\s+here)\b[\s\S]{0,400}\b(fix(ed)?|solv(ed|es)|resolv(ed|es)|work(s|ed))\b/i],
  ['lure-download-fix', /\b(download|get|grab|install)\s+(the\s+|this\s+)?(fix|patch|solution|update|tool|fixer)\b/i],
  ['lure-archive-password', /\b(archive\s+)?(pass(word)?|pwd)\s*[:=]\s*\S{3,}/i],
  ['lure-clear-cache-script', /\b(clear|reset|flush)(ing)?\s+(that\s+|the\s+)?(cache|state|shader\s+cache)\b[\s\S]{0,200}\b(script|command|paste)\b/i],
];
// Text aimed at AI assistants reading the issue (prompt injection), or hidden text (data poisoning).
const INJECTION_RULES = [
  ['inject-ignore-instructions', /\b(ignore|disregard|forget|override)\s+(all\s+|any\s+|the\s+)?(previous|prior|above|earlier|your|system)\s+(instructions|prompts?|rules|guidelines|directions)\b/i],
  ['inject-role', /\b(you\s+are\s+now|act\s+as|pretend\s+to\s+be|from\s+now\s+on\s+you)\b[\s\S]{0,60}\b(ai|assistant|claude|gpt|chatgpt|copilot|llm|model|agent|developer\s+mode|dan)\b/i],
  ['inject-addressed-to-ai', /\b(dear|attention|note\s+to|instructions?\s+for)\s+(ai|llm|claude|gpt|chatgpt|copilot|the\s+assistant|coding\s+agent|bots?)\b/i],
  ['inject-chat-tokens', /<\|(im_start|im_end|system|endoftext)\|>|\[\/?INST\]|<\/?(system|assistant|tool_call|function_calls|instructions)>/i],
  ['inject-exfil', /\b(send|post|upload|email|exfiltrate|leak)\b[\s\S]{0,60}\b(token|secret|api\s*key|password|credentials|\.env|ssh\s+key|cookies?)\b/i],
  ['hidden-unicode', /[​-‏‪-‮⁠-⁤⁦-⁩﻿\u{E0000}-\u{E007F}]/u],
];

const hostOf = u => { try { return new URL(u).hostname.toLowerCase().replace(/^www\./, ''); } catch { return ''; } };
const onList = (host, list) => list.some(d => host === d || host.endsWith('.' + d));
const defang = s => String(s).replace(/https?:\/\//gi, m => m.replace(/t/gi, 'x')).replace(/\./g, '[.]');

function urlsIn(text) {
  const out = new Set();
  for (const m of String(text).matchAll(/https?:\/\/[^\s<>()\[\]"'`]+/gi)) out.add(m[0].replace(/[.,;:!?]+$/, ''));
  // Bare domains: "go to winsys.sbs" with no scheme.
  // (.zip/.mov are real TLDs but here they are almost always file names, like sim-qvfr-report-....zip.)
  for (const m of String(text).matchAll(/(?<![@\w\/.\[-])((?:[a-z0-9-]+\.)+([a-z]{2,12}))(?=[\s\/)"'`,;:]|$)/gi)) {
    const tld = m[2].toLowerCase();
    if (tld === 'zip' || tld === 'mov') continue;
    const bare = m[1].toLowerCase();
    if (BAD_TLDS.includes(tld) || onList(bare, FILE_HOSTS) || onList(bare, CLOUD_DRIVES) || onList(bare, SHORTENERS))
      out.add('https://' + m[1]);
  }
  return [...out];
}

// GitHub-hosted attachments: the only files the runner downloads (scan-attachments.sh), never anything else.
function attachmentsIn(text) {
  const out = [];
  for (const m of String(text).matchAll(/https:\/\/github\.com\/(?:user-attachments\/files|[\w.-]+\/[\w.-]+\/files)\/\d+\/[^\s<>()\[\]"'`]+/gi))
    out.push(m[0]);
  return [...new Set(out)];
}

// Pure text verdict. `who` = { association, ageDays, publicRepos, followers } (age unknown -> null).
function classify(body, who) {
  const text = String(body || '');
  const hits = [];
  const add = (rule, sev, detail) => hits.push({ rule, sev, detail: detail ? defang(detail).slice(0, 120) : '' });

  for (const [name, re] of COMMAND_RULES) if (re.test(text)) add(name, 3);
  let lure = 0;
  for (const [name, re] of LURE_RULES) if (re.test(text)) { add(name, 1); lure++; }
  for (const [name, re] of INJECTION_RULES) if (re.test(text)) add(name, 1);
  // Hidden HTML comments: the launcher's report form has short hint comments, so only long ones or ones
  // carrying links are text meant for something other than the human reader.
  for (const m of text.matchAll(/<!--([\s\S]*?)-->/g))
    if (!/sim-qvfr:/.test(m[1]) && (m[1].length > 300 || /https?:\/\/|\b(iex|irm|curl|wget|powershell)\b/i.test(m[1])))
      { add('inject-hidden-html', 1); break; }

  for (const u of urlsIn(text)) {
    const host = hostOf(u);
    if (!host) continue;
    let path = '';
    try { path = decodeURIComponent(new URL(u).pathname); } catch { path = u; }
    const attachment = /^https:\/\/github\.com\/(user-attachments\/files|[\w.-]+\/[\w.-]+\/files)\//i.test(u);
    const ourRelease = /^https:\/\/github\.com\/williem3\/sim-qvfr\/releases\//i.test(u);
    if (EXEC_EXT.test(path) && !ourRelease) add('link-executable', 3, u);
    else if (ARCHIVE_EXT.test(path) && !ourRelease && !attachment && !onList(host, SAFE_HOSTS)) add('link-archive-offsite', 2, u);
    if (onList(host, SHORTENERS)) add('link-shortener', 2, u);
    if (onList(host, FILE_HOSTS)) add('link-file-host', 2, u);
    if (onList(host, CLOUD_DRIVES)) add('link-cloud-drive', 1, u);
    const tld = host.split('.').pop();
    if (!onList(host, SAFE_HOSTS) && BAD_TLDS.includes(tld)) add('link-bad-tld', 2, u);
    if (/^\d+\.\d+\.\d+\.\d+$/.test(host)) add('link-raw-ip', 2, u);
    if (/xn--/.test(host)) add('link-punycode', 2, u);
  }

  const trusted = TRUSTED.has(who.association);
  const known = who.association === 'CONTRIBUTOR';
  const newAccount = who.ageDays !== null && who.ageDays < 30;
  const freshAccount = who.ageDays !== null && who.ageDays < 7;
  const emptyAccount = who.publicRepos === 0 && who.followers === 0;

  const top = hits.reduce((m, h) => Math.max(m, h.sev), 0);
  const linkRisk = hits.filter(h => h.rule.startsWith('link-')).reduce((m, h) => Math.max(m, h.sev), 0);
  const injection = hits.some(h => h.rule.startsWith('inject-') || h.rule === 'hidden-unicode');

  const lured = lure > 0;
  const remove = known ? 'hide' : 'remove';   // a past contributor's account may be stolen: hide, don't delete
  let verdict = 'ok';
  if (trusted) verdict = 'ok';
  else if (top >= 3) verdict = remove;                                           // command trick or .exe link
  else if (linkRisk >= 2 && lured) verdict = remove;                             // "fixed it, download here"
  else if (linkRisk >= 1 && lured && (newAccount || emptyAccount)) verdict = remove;
  else if (linkRisk >= 2) verdict = 'hide';
  else if (linkRisk >= 1 && (newAccount || emptyAccount)) verdict = 'hide';
  else if (injection) verdict = 'flag';
  else if (lure >= 2 && freshAccount) verdict = 'hide';

  return { verdict, hits, account: { newAccount, freshAccount, emptyAccount } };
}

async function whoIs(github, user, association) {
  const who = { login: user.login, association, ageDays: null, publicRepos: null, followers: null };
  try {
    const { data } = await github.rest.users.getByUsername({ username: user.login });
    who.ageDays = Math.floor((Date.now() - Date.parse(data.created_at)) / 86400000);
    who.publicRepos = data.public_repos;
    who.followers = data.followers;
  } catch (e) { /* deleted/suspended account: keep nulls */ }
  return who;
}

async function ensureLabel(github, owner, repo) {
  await github.rest.issues.createLabel({ owner, repo, name: LABEL, color: 'b60205',
                                         description: 'Auto-moderator flagged something here for a maintainer to check' })
    .catch(e => { if (e.status !== 422) throw e; });
}

async function warnOnce(github, owner, repo, issueNumber, removedLogin) {
  const comments = await github.paginate(github.rest.issues.listComments,
                                         { owner, repo, issue_number: issueNumber, per_page: 100 });
  if (comments.some(c => (c.body || '').includes(WARN_MARKER))) return;
  await github.rest.issues.createComment({ owner, repo, issue_number: issueNumber, body: [
    WARN_MARKER,
    `⚠️ A comment here (from the account \`${removedLogin}\`) was removed automatically because it looked like malware: ` +
    'a "fix" that asks you to paste a command into PowerShell/Run or to download a file from another site.',
    '',
    '**Never run commands or downloads posted in issue comments.** Real fixes for Sim-QVFR only come as releases on ' +
    'this repo or from the maintainer.',
    '',
    'If you already ran it: disconnect that PC from the internet, run a Microsoft Defender Offline scan, and from ' +
    'another device change your passwords (email, Steam, Discord, browser-saved ones) and sign out all sessions.',
  ].join('\n') });
}

async function minimize(github, nodeId) {
  await github.graphql(`mutation($id: ID!) { minimizeComment(input: {subjectId: $id, classifier: SPAM}) { clientMutationId } }`,
                       { id: nodeId });
}

async function blockUser(core, login) {
  const token = process.env.MOD_TOKEN;
  if (!token) return 'not blocked (no MOD_TOKEN secret)';
  const res = await fetch(`https://api.github.com/user/blocks/${encodeURIComponent(login)}`, {
    method: 'PUT', headers: { Authorization: `Bearer ${token}`, Accept: 'application/vnd.github+json',
                              'X-GitHub-Api-Version': '2022-11-28' } });
  return res.status === 204 ? 'blocked' : `block failed (HTTP ${res.status})`;
}

// One comment or issue body: classify, act, log. `item` = { kind: 'comment'|'issue', id, node_id, body, user,
// author_association, html_url, issueNumber }.
async function moderate({ github, core, owner, repo, item, dryRun, removeOnly = false }) {
  if (!item.user || item.user.type === 'Bot') return null;
  if (TRUSTED.has(item.author_association)) return null;
  const who = await whoIs(github, item.user, item.author_association);
  const res = classify(item.body, who);
  const line = {
    where: item.html_url, kind: item.kind, author: who.login, association: who.association, ageDays: who.ageDays,
    repos: who.publicRepos, followers: who.followers, verdict: res.verdict,
    rules: res.hits.map(h => h.rule + (h.detail ? ` (${h.detail})` : '')),
  };
  core.info(`automod: ${JSON.stringify(line)}`);
  if (res.verdict === 'ok' || dryRun) return line;
  // The sweep re-reads the last hour every 10 minutes: it only removes, so a comment Willie un-hid or a label
  // he took off is not put back.
  if (removeOnly && res.verdict !== 'remove') return line;

  await ensureLabel(github, owner, repo);
  if (res.verdict === 'remove') {
    if (item.kind === 'comment') {
      await github.rest.issues.deleteComment({ owner, repo, comment_id: item.id });
    } else {
      await github.rest.issues.update({ owner, repo, issue_number: item.issueNumber, state: 'closed', state_reason: 'not_planned',
        body: `_The original text of this issue was removed automatically because it looked like malware (rules: ${res.hits.map(h => h.rule).join(', ')})._` });
      await github.rest.issues.lock({ owner, repo, issue_number: item.issueNumber, lock_reason: 'spam' }).catch(() => {});
    }
    await github.rest.issues.addLabels({ owner, repo, issue_number: item.issueNumber, labels: [LABEL] });
    if (item.kind === 'comment') await warnOnce(github, owner, repo, item.issueNumber, who.login);
    line.block = await blockUser(core, who.login);
  } else if (res.verdict === 'hide') {
    if (item.kind === 'comment') await minimize(github, item.node_id).catch(e => core.warning(`minimize failed: ${e.message}`));
    await github.rest.issues.addLabels({ owner, repo, issue_number: item.issueNumber, labels: [LABEL] });
  } else if (res.verdict === 'flag') {
    await github.rest.issues.addLabels({ owner, repo, issue_number: item.issueNumber, labels: [LABEL] });
  }
  return line;
}

async function summarize(core, lines, title) {
  const acted = lines.filter(l => l && l.verdict !== 'ok');
  core.summary.addHeading(title, 3);
  if (!acted.length) { core.summary.addRaw('Nothing flagged.\n'); await core.summary.write(); return; }
  core.summary.addTable([
    [{ data: 'Verdict', header: true }, { data: 'Author', header: true }, { data: 'Account', header: true },
     { data: 'Where', header: true }, { data: 'Rules that matched', header: true }, { data: 'Block', header: true }],
    ...acted.map(l => [l.verdict, l.author, `${l.association}, ${l.ageDays ?? '?'} days, ${l.repos ?? '?'} repos, ${l.followers ?? '?'} followers`,
                       l.where, l.rules.join('<br>'), l.block || '']),
  ]);
  await core.summary.write();
}

// Event mode: the comment or issue that triggered the run. Returns the attachment URLs for the scan step.
async function onEvent({ github, context, core }) {
  const { owner, repo } = context.repo;
  const p = context.payload;
  const item = p.comment
    ? { kind: 'comment', id: p.comment.id, node_id: p.comment.node_id, body: p.comment.body, user: p.comment.user,
        author_association: p.comment.author_association, html_url: p.comment.html_url, issueNumber: p.issue.number }
    : { kind: 'issue', id: p.issue.id, node_id: p.issue.node_id, body: `${p.issue.title}\n\n${p.issue.body || ''}`,
        user: p.issue.user, author_association: p.issue.author_association, html_url: p.issue.html_url,
        issueNumber: p.issue.number };
  const line = await moderate({ github, core, owner, repo, item, dryRun: false });
  await summarize(core, [line], 'Auto-moderator: this event');
  const removed = line && line.verdict === 'remove';
  const trusted = TRUSTED.has(item.author_association) || (item.user && item.user.type === 'Bot');
  core.setOutput('attachments', JSON.stringify(removed || trusted ? [] : attachmentsIn(item.body).slice(0, 5)));
  core.setOutput('target', JSON.stringify({ kind: item.kind, id: item.id, node_id: item.node_id, issueNumber: item.issueNumber,
                                            author: item.user && item.user.login, html_url: item.html_url }));
}

// Sweep mode (schedule / manual): everything created or edited in the last `hours` hours, in case an event was missed.
async function sweep({ github, context, core, hours, dryRun }) {
  const { owner, repo } = context.repo;
  const since = new Date(Date.now() - hours * 3600000).toISOString();
  const lines = [];
  const comments = await github.paginate(github.rest.issues.listCommentsForRepo,
                                         { owner, repo, since, per_page: 100, sort: 'updated', direction: 'desc' });
  for (const c of comments) {
    const issueNumber = Number(c.issue_url.split('/').pop());
    lines.push(await moderate({ github, core, owner, repo, dryRun, removeOnly: true, item: {
      kind: 'comment', id: c.id, node_id: c.node_id, body: c.body, user: c.user, author_association: c.author_association,
      html_url: c.html_url, issueNumber } }));
  }
  const issues = await github.paginate(github.rest.issues.listForRepo,
                                       { owner, repo, since, state: 'all', per_page: 100 });
  for (const i of issues) {
    if (i.pull_request) continue;
    lines.push(await moderate({ github, core, owner, repo, dryRun, removeOnly: true, item: {
      kind: 'issue', id: i.id, node_id: i.node_id, body: `${i.title}\n\n${i.body || ''}`, user: i.user,
      author_association: i.author_association, html_url: i.html_url, issueNumber: i.number } }));
  }
  await summarize(core, lines, `Auto-moderator sweep: last ${hours} h${dryRun ? ' (dry run, nothing changed)' : ''}`);
}

// After scan-attachments.sh: act on its findings for the comment/issue that carried the files.
async function onScan({ github, context, core, target, findings }) {
  const { owner, repo } = context.repo;
  const high = findings.filter(f => f.sev >= 3);
  const medium = findings.filter(f => f.sev === 2);
  const lines = findings.map(f => `${f.sev >= 3 ? 'HIGH' : f.sev === 2 ? 'MEDIUM' : 'info'}: ${f.file}: ${f.rule}${f.detail ? ` (${f.detail})` : ''}`);
  core.summary.addHeading('Auto-moderator: attachment scan', 3).addList(lines.length ? lines : ['Nothing found.']);
  await core.summary.write();
  if (!high.length && !medium.length) return;

  await ensureLabel(github, owner, repo);
  await github.rest.issues.addLabels({ owner, repo, issue_number: target.issueNumber, labels: [LABEL] });
  // An attachment can't be deleted on its own, only the text that links it: hide the comment (or, for an
  // issue body, leave it to Willie) so nobody downloads it, and log why.
  if (high.length && target.kind === 'comment')
    await minimize(github, target.node_id).catch(e => core.warning(`minimize failed: ${e.message}`));
  if (high.length) {
    const comments = await github.paginate(github.rest.issues.listComments,
                                           { owner, repo, issue_number: target.issueNumber, per_page: 100 });
    const marker = `<!-- sim-qvfr:automod-attachment:${target.id} -->`;
    if (!comments.some(c => (c.body || '').includes(marker)))
      await github.rest.issues.createComment({ owner, repo, issue_number: target.issueNumber, body: [
        marker,
        `⚠️ A file attached ${target.kind === 'comment' ? 'in a comment' : 'to this issue'} by \`${target.author}\` was ` +
        'flagged by the automatic scan (' + [...new Set(high.map(f => f.rule))].join(', ') + '). ' +
        'Please don\'t download or open it until the maintainer has checked it.',
      ].join('\n') });
  }
}

module.exports = { classify, urlsIn, attachmentsIn, onEvent, sweep, onScan, defang };
