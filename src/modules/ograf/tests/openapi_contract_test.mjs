import assert from 'node:assert/strict';
import { readFile, readdir } from 'node:fs/promises';
import { dirname, join, resolve } from 'node:path';
import Ajv2020 from 'ajv/dist/2020.js';
import YAML from 'yaml';

const [snapshotPath, capturePath] = process.argv.slice(2);
assert.ok(snapshotPath && capturePath, 'Usage: openapi_contract_test.mjs <snapshot> <router capture>');

const contract = YAML.parse(await readFile(snapshotPath, 'utf8'), { uniqueKeys: true });
assert.equal(contract.openapi, '3.0.3');
const ajv = new Ajv2020({ strict: false, allErrors: true, validateFormats: false });
const schemaRoot = resolve(dirname(snapshotPath), '../json-schemas');
async function addLocalSchemas(directory) {
  for (const entry of await readdir(directory, { withFileTypes: true })) {
    const path = join(directory, entry.name);
    if (entry.isDirectory()) await addLocalSchemas(path);
    else if (entry.name.endsWith('.json')) ajv.addSchema(JSON.parse(await readFile(path, 'utf8')));
  }
}
await addLocalSchemas(schemaRoot);
const openapiId = 'https://ograf.ebu.io/v1/specification/open-api/server-api.yaml';
ajv.addSchema(contract, openapiId);

const captures = JSON.parse(await readFile(capturePath, 'utf8'));
const required = new Set();
for (const [path, methods] of Object.entries(contract.paths)) {
  for (const method of Object.keys(methods)) {
    if (['get', 'post', 'put', 'delete'].includes(method)) required.add(`${method.toUpperCase()} ${path}`);
  }
}
const observed = new Set();
let httpResponses = 0;
for (const record of captures) {
  const key = `${record.method} ${record.path}`;
  assert.ok(required.has(key), `Unexpected operation ${key}`);
  observed.add(key);
  if (record.transport === 'http') httpResponses++;

  const operation = contract.paths[record.path][record.method.toLowerCase()];
  const status = String(record.status);
  const response = operation.responses[status];
  assert.ok(response, `${key}: HTTP ${status} is absent from the pinned OpenAPI contract`);
  const media = response.content?.[record.contentType];
  assert.ok(media, `${key}: ${record.contentType} is absent for HTTP ${status}`);
  if (record.contentType.startsWith('image/')) {
    assert.ok(record.bodyLength > 8, `${key}: empty binary image`);
    continue;
  }

  const escapedPath = record.path.replaceAll('~', '~0').replaceAll('/', '~1');
  if (Object.hasOwn(record, 'requestBody')) {
    const validateRequest = ajv.compile({
      $ref: `${openapiId}#/paths/${escapedPath}/${record.method.toLowerCase()}/requestBody/content/application~1json/schema`,
    });
    assert.ok(validateRequest(record.requestBody), `${key} request: ${ajv.errorsText(validateRequest.errors)}`);
  }
  const escapedMedia = record.contentType.replaceAll('/', '~1');
  const validator = ajv.compile({
    $ref: `${openapiId}#/paths/${escapedPath}/${record.method.toLowerCase()}/responses/${status}/content/${escapedMedia}/schema`,
  });
  assert.ok(validator(record.body), `${key} HTTP ${status}: ${ajv.errorsText(validator.errors)}`);
}
assert.deepEqual(observed, required, `Not all pinned OpenAPI operations were exercised`);
assert.ok(httpResponses > 0, 'No real HTTP response was checked');
console.log(`Validated ${captures.length} compiled-router/HTTP responses across ${observed.size} OpenAPI operations.`);
