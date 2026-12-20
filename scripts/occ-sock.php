#!/usr/bin/env php
<?php
/*
 * Unix-socket occ mint listener for vfs_davix sidecar mode.
 * Copyright (C) Thorben Jändling 2026
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

$sockPath = getenv('OCC_SOCK') ?: '/run/nc-neighbour/occ.sock';
$occ = getenv('OCC') ?: '/var/www/html/occ';
$php = getenv('PHP') ?: '/usr/local/bin/php';
$timeout = (int) (getenv('OCC_SOCK_TIMEOUT') ?: '15');
if ($timeout <= 0) {
	$timeout = 15;
}

const USER_RE = '/^[A-Za-z0-9._-]{1,127}$/';
const NAME_RE = '/^[A-Za-z0-9._@-]{1,127}$/';
const ID_RE = '/^[A-Za-z0-9_-]{1,31}$/';

function reply($conn, $exit, $out, $err)
{
	$json = json_encode(
		array(
			'exit' => (int) $exit,
			'out' => (string) $out,
			'err' => (string) $err,
		),
		JSON_UNESCAPED_SLASHES | JSON_UNESCAPED_UNICODE
	);
	if ($json === false) {
		$json = '{"exit":1,"out":"","err":"json encode failed"}';
	}
	fwrite($conn, $json . "\n");
}

function occ_argv($op, $user, $id, $name)
{
	global $php, $occ;
	switch ($op) {
	case 'token-list':
		return array($php, $occ, 'user:auth-tokens:list', '--output=json', $user);
	case 'token-delete':
		return array($php, $occ, 'user:auth-tokens:delete', $user, $id);
	case 'token-add':
		/* No --password-from-env: empty NC_PASS is an error. -n mints
		 * a device token without the user's login password (OIDC). */
		return array($php, $occ, 'user:auth-tokens:add', '--name=' . $name, '-n', $user);
	default:
		return null;
	}
}

function run_occ($argv)
{
	$env = getenv();
	if (!is_array($env)) {
		$env = array();
	}
	$env['NC_PASS'] = '';
	$spec = array(
		0 => array('file', '/dev/null', 'r'),
		1 => array('pipe', 'w'),
		2 => array('pipe', 'w'),
	);
	$proc = proc_open($argv, $spec, $pipes, null, $env);
	if (!is_resource($proc)) {
		return array(1, '', 'proc_open failed');
	}
	$out = stream_get_contents($pipes[1]);
	$err = stream_get_contents($pipes[2]);
	fclose($pipes[1]);
	fclose($pipes[2]);
	$code = proc_close($proc);
	if ($code === -1) {
		$code = 1;
	}
	return array($code, (string) $out, (string) $err);
}

function handle_line($line)
{
	$req = json_decode($line, true);
	if (!is_array($req) || !isset($req['op']) || !is_string($req['op'])) {
		return array(2, '', 'invalid json');
	}
	$op = $req['op'];
	if ($op !== 'token-list' && $op !== 'token-delete' && $op !== 'token-add') {
		return array(2, '', 'op not allowed');
	}
	$user = isset($req['user']) ? (string) $req['user'] : '';
	if (!preg_match(USER_RE, $user)) {
		return array(2, '', 'invalid user');
	}
	$id = '';
	$name = '';
	if ($op === 'token-delete') {
		$id = isset($req['id']) ? (string) $req['id'] : '';
		if (!preg_match(ID_RE, $id)) {
			return array(2, '', 'invalid id');
		}
	}
	if ($op === 'token-add') {
		$name = isset($req['name']) ? (string) $req['name'] : '';
		if (!preg_match(NAME_RE, $name)) {
			return array(2, '', 'invalid name');
		}
	}
	$argv = occ_argv($op, $user, $id, $name);
	if ($argv === null) {
		return array(2, '', 'op not allowed');
	}
	list($exit, $out, $err) = run_occ($argv);
	if ($op === 'token-add' && $exit === 0 &&
	    preg_match('/app password:\s*(\S+)/i', $out, $m)) {
		$out = 'app password: ' . $m[1] . "\n";
	}
	return array($exit, $out, $err);
}

$dir = dirname($sockPath);
if ($dir !== '' && $dir !== '.' && !is_dir($dir)) {
	if (!mkdir($dir, 0770, true) && !is_dir($dir)) {
		fwrite(STDERR, "mkdir {$dir} failed\n");
		exit(1);
	}
}
if (file_exists($sockPath)) {
	unlink($sockPath);
}

$errNo = 0;
$errStr = '';
$server = stream_socket_server('unix://' . $sockPath, $errNo, $errStr, STREAM_SERVER_BIND | STREAM_SERVER_LISTEN);
if ($server === false) {
	fwrite(STDERR, "listen {$sockPath}: {$errStr}\n");
	exit(1);
}
chmod($sockPath, 0660);

while (true) {
	$conn = @stream_socket_accept($server, -1);
	if ($conn === false) {
		continue;
	}
	stream_set_timeout($conn, $timeout);
	$line = fgets($conn);
	if ($line === false || $line === '') {
		reply($conn, 2, '', 'empty request');
		fclose($conn);
		continue;
	}
	list($exit, $out, $err) = handle_line(trim($line));
	reply($conn, $exit, $out, $err);
	fclose($conn);
}
