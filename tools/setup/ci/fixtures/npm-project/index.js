'use strict';
const ms = require('ms');
const semver = require('semver');

function describeRelease(version, age) {
  const parsed = semver.parse(version);
  if (!parsed) throw new Error(`invalid version: ${version}`);
  return `${parsed.major}.${parsed.minor} (${ms(ms(age), { long: true })} old)`;
}

function newest(versions) {
  return versions.filter((v) => semver.valid(v)).sort(semver.rcompare)[0];
}

module.exports = { describeRelease, newest };
