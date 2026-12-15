// Takes the zip files people attached to issues (Report an issue / Export logs zips, any .zip upload) off the
// issue and its comments: an issue's logs can name the player (SteamID, Steam or driver name), and the issue is
// public. Run by .github/workflows/strip-issue-zips.yml when an issue closes, or by hand over many issues.
// Offline check: node .github/zip-cleanup/test-strip-zips.js
//
// What GitHub allows: the text that links a zip can be edited out, and a comment that held nothing but zips can be
// deleted (its edit history goes with it). The uploaded file itself stays at its user-attachments URL, and an
// edited issue body keeps the old text in its edit history; only GitHub Support purges those.
'use strict';

const NOTE = '_(log zip removed: issue logs can contain personal data)_';

// A zip uploaded to GitHub: markdown link [name.zip](url) or a bare URL, on user-attachments (today) or the older
// files/ form.
const ZIP_URL = String.raw`https://github\.com/(?:user-attachments/files|[\w.-]+/[\w.-]+/files)/\d+/[^\s)\]]+\.zip`;
const LINK = new RegExp(String.raw`\[[^\]\n]*\]\(${ZIP_URL}\)`, 'gi');
const BARE = new RegExp(ZIP_URL, 'gi');

// `text` without its zip links: { text, removed (the URLs), onlyZips (nothing else was in it) }.
function strip(text) {
  const removed = [];
  const keep = (url) => { removed.push(url); return NOTE; };
  let out = (text || '').replace(LINK, (link) => keep(link.slice(link.lastIndexOf('(') + 1, -1)));
  out = out.replace(BARE, (url) => keep(url));
  const rest = out.split(NOTE).join('').replace(/[\s\-*_>]/g, '');
  return { text: out, removed, onlyZips: removed.length > 0 && rest === '' };
}

// One issue and its comments. `deleteZipOnly`: a comment that held nothing but zips is deleted, not edited.
async function cleanIssue({ github, context, core, number, dryRun, deleteZipOnly }) {
  const { owner, repo } = context.repo;
  const done = [];
  const issue = (await github.rest.issues.get({ owner, repo, issue_number: number })).data;
  const body = strip(issue.body);
  if (body.removed.length) {
    done.push(`#${number} body: ${body.removed.length} zip(s) ${dryRun ? 'would be ' : ''}removed`);
    if (!dryRun)
      await github.rest.issues.update({ owner, repo, issue_number: number, body: body.text });
  }
  const comments = await github.paginate(github.rest.issues.listComments, { owner, repo, issue_number: number, per_page: 100 });
  for (const c of comments) {
    const s = strip(c.body);
    if (!s.removed.length)
      continue;
    const del = deleteZipOnly && s.onlyZips;
    done.push(`#${number} comment ${c.id} (${c.user && c.user.login}): ${s.removed.length} zip(s) ${dryRun ? 'would be ' : ''}` +
              (del ? 'deleted with the comment' : 'removed'));
    if (dryRun)
      continue;
    if (del)
      await github.rest.issues.deleteComment({ owner, repo, comment_id: c.id });
    else
      await github.rest.issues.updateComment({ owner, repo, comment_id: c.id, body: s.text });
  }
  for (const line of done)
    core.info(line);
  return done;
}

// Many issues: `numbers` (a list), else every issue in `state` (open, closed, all), pull requests left out;
// `skip` issue numbers left alone.
async function sweep({ github, context, core, numbers, state, skip, dryRun, deleteZipOnly }) {
  const { owner, repo } = context.repo;
  let list = numbers && numbers.length ? numbers : null;
  if (!list) {
    const issues = await github.paginate(github.rest.issues.listForRepo, { owner, repo, state: state || 'closed', per_page: 100 });
    list = issues.filter((i) => !i.pull_request).map((i) => i.number);
  }
  const skipped = new Set(skip || []);
  const all = [];
  for (const number of list.filter((n) => !skipped.has(n)))
    all.push(...await cleanIssue({ github, context, core, number, dryRun, deleteZipOnly }));
  await core.summary.addHeading(dryRun ? 'Issue zips: dry run (nothing changed)' : 'Issue zips removed')
    .addList(all.length ? all : ['no zip links found']).write();
  return all;
}

// "1, 2 3" -> [1, 2, 3]
function numberList(text) {
  return String(text || '').split(/[\s,]+/).filter(Boolean).map(Number).filter((n) => Number.isInteger(n) && n > 0);
}

module.exports = { strip, cleanIssue, sweep, numberList, NOTE };
