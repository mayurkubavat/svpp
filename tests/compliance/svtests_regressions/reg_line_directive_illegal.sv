/*
:name: reg_line_directive_illegal
:description: Regression for IEEE §22.12 illegal `line level validation
:tags: 22.12
:type: preprocessing
:should_fail_because: The level parameter shall be 0, 1, or 2
*/
`line 1 "bad.sv" 3
