SECTIONS
{
    .carafe_modules : ALIGN(8)
    {
        __start_carafe_modules = .;
        KEEP(*(.carafe_modules .carafe_modules.*))
        __stop_carafe_modules = .;
    }
}
INSERT AFTER .data;
