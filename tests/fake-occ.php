#!/usr/bin/env php
<?php
/*
 * PHP wrapper so occ-sock.php can proc_open(php, fake-occ.php, …).
 * The shell stub stays argv0 for the vfs exec path.
 */
$sh = __DIR__ . '/fake-occ';
array_shift($argv);
$cmd = escapeshellarg($sh);
foreach ($argv as $a) {
	$cmd .= ' ' . escapeshellarg($a);
}
passthru($cmd, $code);
exit($code);
