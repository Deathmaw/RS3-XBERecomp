# xbe_dw.ps1 <xbe> find <dword hex> | read <va hex> <count> | calls <va hex> (E8 calls to it)| read <va hex> <count>
param($xbe, $op, $a, $c = 8)
$d=[IO.File]::ReadAllBytes($xbe); $b=[BitConverter]::ToUInt32($d,0x104); $n=[BitConverter]::ToUInt32($d,0x11C); $sp=[BitConverter]::ToUInt32($d,0x120)-$b
$secs=0..($n-1)|%{ $o=$sp+$_*0x38; ,@([BitConverter]::ToUInt32($d,$o+4),[BitConverter]::ToUInt32($d,$o+12),[BitConverter]::ToUInt32($d,$o+16)) }
$v=[Convert]::ToUInt32($a,16)
if ($op -eq 'calls') { foreach($s in $secs){ for($p=$s[1];$p -lt $s[1]+$s[2]-5;$p++){ if($d[$p] -eq 0xE8){ $at=$s[0]+$p-$s[1]; if(((([int64]$at+5+[BitConverter]::ToInt32($d,$p+1)) -band 0xFFFFFFFFL)) -eq $v){ '{0:X}' -f $at } } } }; return }
if ($op -eq 'find') { foreach($s in $secs){ for($p=$s[1];$p -lt $s[1]+$s[2]-4;$p++){ if([BitConverter]::ToUInt32($d,$p) -eq $v){ '{0:X}' -f ($s[0]+$p-$s[1]) } } } }
else { foreach($s in $secs){ if($v -ge $s[0] -and $v -lt $s[0]+$s[2]){ $o=$s[1]+($v-$s[0]); ((0..($c-1))|%{ '{0:X}' -f [BitConverter]::ToUInt32($d,$o+4*$_) }) -join ' ' } } }
