#version 450

// Sun shadow fragment stage: empty on purpose. The shadow pass renders depth
// only (no color attachments); alpha tested cutouts cast solid shadows until
// the pass grows a discard variant.

void main()
{
}
