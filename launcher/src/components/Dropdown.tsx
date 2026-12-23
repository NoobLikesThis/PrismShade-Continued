import { useEffect, useId, useRef, useState } from "react";
import { RiArrowDownSLine, RiCheckLine } from "@remixicon/react";

// A list we draw ourselves.
//
// The platform's `<select>` popup ignores page colours on Windows: the rows come up
// white with white text, and no amount of `option { }` reaches them. So the button,
// the menu and the highlight are ours, and they follow the theme like everything
// else in the window.

export interface DropdownOption {
   value: string;
   label: string;
}

export interface DropdownGroup {
   label: string;
   options: readonly DropdownOption[];
}

interface DropdownProps {
   value: string | null;
   label: string;
   options?: readonly DropdownOption[];
   groups?: readonly DropdownGroup[];
   placeholder?: string;
   disabled?: boolean;
   onChange: (value: string) => void;
}

export function Dropdown({
   value,
   label,
   options = [],
   groups = [],
   placeholder = "Automatic",
   disabled = false,
   onChange,
}: DropdownProps) {
   const [open, setOpen] = useState(false);
   const [active, setActive] = useState(0);
   const root = useRef<HTMLDivElement | null>(null);
   const trigger = useRef<HTMLButtonElement | null>(null);
   const id = useId();

   const flat: DropdownOption[] = groups.length > 0 ? groups.flatMap((group) => group.options) : [...options];
   const current = flat.find((option) => option.value === value) ?? null;

   useEffect(() => {
      if (!open) return;

      const onPointer = (event: PointerEvent) => {
         if (root.current !== null && !root.current.contains(event.target as Node)) setOpen(false);
      };
      const onKey = (event: KeyboardEvent) => {
         if (event.key === "Escape" || event.key === "Tab") {
            if (event.key === "Escape") {
               event.stopPropagation();
               trigger.current?.focus();
            }
            setOpen(false);
            return;
         }
         if (event.key === "ArrowDown" || event.key === "ArrowUp") {
            event.preventDefault();
            const step = event.key === "ArrowDown" ? 1 : -1;
            setActive((index) => (flat.length === 0 ? 0 : (index + step + flat.length) % flat.length));
            return;
         }
         if (event.key === "Enter" || event.key === " ") {
            if (flat.length === 0) return;
            event.preventDefault();
            onChange(flat[Math.min(active, flat.length - 1)].value);
            setOpen(false);
            trigger.current?.focus();
         }
      };

      window.addEventListener("pointerdown", onPointer);
      window.addEventListener("keydown", onKey);
      return () => {
         window.removeEventListener("pointerdown", onPointer);
         window.removeEventListener("keydown", onKey);
      };
   }, [open, active, flat, onChange]);

   const openMenu = () => {
      if (disabled) return;
      const at = flat.findIndex((option) => option.value === value);
      setActive(at >= 0 ? at : 0);
      setOpen((was) => !was);
   };

   const row = (option: DropdownOption, index: number) => (
      <button
         key={`${option.value}:${index}`}
         id={`${id}-${index}`}
         type="button"
         role="option"
         tabIndex={-1}
         aria-selected={option.value === value}
         className={
            option.value === value ? "dropdown__option is-selected" : index === active ? "dropdown__option is-active" : "dropdown__option"
         }
         onPointerEnter={() => setActive(index)}
         onClick={() => {
            onChange(option.value);
            setOpen(false);
            trigger.current?.focus();
         }}
      >
         <span className="dropdown__label">{option.label}</span>
         {option.value === value ? <RiCheckLine size={14} aria-hidden="true" /> : null}
      </button>
   );

   let cursor = 0;

   return (
      <div className="dropdown" ref={root}>
         <button
            ref={trigger}
            type="button"
            className="dropdown__button"
            aria-haspopup="listbox"
            aria-expanded={open}
            aria-label={label}
            aria-controls={id}
            aria-activedescendant={open && flat.length > 0 ? `${id}-${Math.min(active, flat.length - 1)}` : undefined}
            disabled={disabled}
            onClick={openMenu}
         >
            <span className="dropdown__value">{current?.label ?? placeholder}</span>
            <RiArrowDownSLine size={15} aria-hidden="true" />
         </button>

         {open ? (
            <div className="dropdown__menu" id={id} role="listbox" aria-label={label}>
               {groups.length > 0
                  ? groups.map((group) => (
                       <div className="dropdown__group" key={group.label}>
                          <span className="dropdown__group-title">{group.label}</span>
                          {group.options.map((option) => {
                             const index = cursor++;
                             return row(option, index);
                          })}
                       </div>
                    ))
                  : options.map((option) => {
                       const index = cursor++;
                       return row(option, index);
                    })}
            </div>
         ) : null}
      </div>
   );
}
